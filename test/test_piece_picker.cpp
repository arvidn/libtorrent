/*

Copyright (c) 2005, 2007-2010, 2012-2022, Arvid Norberg
Copyright (c) 2016, 2018, 2020-2021, Alden Torres
Copyright (c) 2016, Andrei Kurushin
Copyright (c) 2019, Steven Siloti
Copyright (c) 2021, Mark Scott
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/piece_picker.hpp"
#include "libtorrent/aux_/torrent_peer.hpp"
#include "libtorrent/bitfield.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/units.hpp"

#include <memory>
#include <functional>
#include <algorithm>
#include <vector>
#include <set>
#include <map>
#include <iostream>

#include "test.hpp"
#include "test_utils.hpp"

using namespace lt;
using namespace lt::aux;
using namespace std::placeholders;

namespace {

const int blocks_per_piece = 4;
const int default_piece_size = blocks_per_piece * default_block_size;

typed_bitfield<piece_index_t> string2vec(char const* have_str)
{
	const int num_pieces = int(strlen(have_str));
	typed_bitfield<piece_index_t> have(num_pieces, false);
	for (auto i = 0_piece; i < have.end_index(); ++i)
		if (have_str[static_cast<int>(i)] != ' ') have.set_bit(i);
	return have;
}

tcp::endpoint endp;
ipv4_peer tmp0(endp, false, {});
ipv4_peer tmp1(endp, false, {});
ipv4_peer tmp2(endp, false, {});
ipv4_peer tmp3(endp, false, {});
ipv4_peer tmp4(endp, false, {});
ipv4_peer tmp5(endp, false, {});
ipv4_peer tmp6(endp, false, {});
ipv4_peer tmp7(endp, false, {});
ipv4_peer tmp8(endp, false, {});
ipv4_peer tmp9(endp, false, {});
ipv4_peer peer_struct(endp, true, {});
ipv4_peer* tmp_peer = &tmp1;

static std::vector<piece_index_t> const empty_vector;

#if TORRENT_USE_ASSERTS
namespace { // TODO: remove the nested namespace
	static struct initializer
	{
		initializer()
		{
			tmp0.in_use = true;
			tmp1.in_use = true;
			tmp2.in_use = true;
			tmp3.in_use = true;
			tmp4.in_use = true;
			tmp5.in_use = true;
			tmp6.in_use = true;
			tmp7.in_use = true;
			tmp8.in_use = true;
			tmp9.in_use = true;
			peer_struct.in_use = true;
		}

	} initializer_dummy;
}
#endif

// availability is a string where each character is the
// availability of that piece, '1', '2' etc.
// have_str is a string where each character represents a
// piece, ' ' means we don't have the piece and any other
// character means we have it
std::shared_ptr<piece_picker> setup_picker(
	char const* availability
	, char const* have_str
	, char const* priority
	, char const* partial
	, int const piece_size = default_piece_size)
{
	const int num_pieces = int(strlen(availability));
	TORRENT_ASSERT(int(strlen(have_str)) == num_pieces);

	auto p = std::make_shared<piece_picker>(
		std::int64_t(num_pieces) * piece_size, piece_size);

	for (auto i = 0_piece; i < piece_index_t(num_pieces); ++i)
	{
		const int avail = availability[static_cast<int>(i)] - '0';
		assert(avail >= 0);

		static const torrent_peer* peers[10] = { &tmp0, &tmp1, &tmp2
			, &tmp3, &tmp4, &tmp5, &tmp6, &tmp7, &tmp8, &tmp9 };
		TORRENT_ASSERT(avail < 10);
		for (int j = 0; j < avail; ++j) p->inc_refcount(i, peers[j]);
	}

	auto have = string2vec(have_str);

	for (auto i = 0_piece; i < have.end_index(); ++i)
	{
		int const idx = static_cast<int>(i);
		if (partial[idx] == 0) break;

		if (partial[idx] == ' ') continue;

		int blocks = 0;
		if (partial[idx] >= '0' && partial[idx] <= '9')
			blocks = partial[idx] - '0';
		else
			blocks = partial[idx] - 'a' + 10;

		int counter = 0;
		for (int j = 0; j < 4; ++j)
		{
			TEST_CHECK(!p->is_finished(piece_block(i, j)));
			if ((blocks & (1 << j)) == 0) continue;
			++counter;
			bool ret = p->mark_as_downloading(piece_block(i, j), tmp_peer);
			TEST_CHECK(ret == true);
			TEST_CHECK(p->is_requested(piece_block(i, j)) == ((blocks & (1 << j)) != 0));
			p->mark_as_writing(piece_block(i, j), tmp_peer);
			TEST_CHECK(!p->is_finished(piece_block(i, j)));
			// trying to mark a block as requested after it has been completed
			// should fail (return false)
			ret = p->mark_as_downloading(piece_block(i, j), tmp_peer);
			TEST_CHECK(ret == false);
			p->mark_as_finished(piece_block(i, j), tmp_peer);

			TEST_CHECK(p->is_downloaded(piece_block(i, j)) == ((blocks & (1 << j)) != 0));
			TEST_CHECK(p->is_finished(piece_block(i, j)) == ((blocks & (1 << j)) != 0));
		}

		piece_picker::downloading_piece st;
		p->piece_info(i, st);
		TEST_EQUAL(int(st.writing), 0);
		TEST_EQUAL(int(st.requested), 0);
		TEST_EQUAL(int(st.index), idx);

		TEST_EQUAL(st.finished, counter);
		TEST_EQUAL(st.finished + st.requested + st.writing, counter);

		TEST_CHECK(p->is_piece_finished(i) == (counter == 4));
	}

	for (auto i = 0_piece; i < piece_index_t(num_pieces); ++i)
	{
		int const idx = static_cast<int>(i);
		if (priority[idx] == 0) break;
		download_priority_t const prio((priority[idx] - '0') & 0xff);
		p->set_piece_priority(i, prio);

		TEST_CHECK(p->piece_priority(i) == prio);
	}

	for (auto i = 0_piece; i < piece_index_t(num_pieces); ++i)
	{
		if (!have[i]) continue;
		p->piece_flushed(i);
		for (int j = 0; j < blocks_per_piece; ++j)
			TEST_CHECK(p->is_finished(piece_block(i, j)));
	}

	aux::vector<int, piece_index_t> availability_vec;
	p->get_availability(availability_vec);
	for (auto i = 0_piece; i < piece_index_t(num_pieces); ++i)
	{
		const int avail = availability[static_cast<int>(i)] - '0';
		assert(avail >= 0);
		TEST_CHECK(avail == availability_vec[i]);
	}

#if TORRENT_USE_INVARIANT_CHECKS
	p->check_invariant();
#endif
	return p;
}

bool verify_pick(std::shared_ptr<piece_picker> p
	, std::vector<piece_block> const& picked, bool allow_multi_blocks = false)
{
#if TORRENT_USE_INVARIANT_CHECKS
	p->check_invariant();
#endif
	if (!allow_multi_blocks)
	{
		for (std::vector<piece_block>::const_iterator i = picked.begin()
			, end(picked.end()); i != end; ++i)
		{
			if (p->num_peers(*i) > 0) return false;
		}
	}

	// make sure there are no duplicated
	std::set<piece_block> blocks;
	std::copy(picked.begin(), picked.end()
		, std::insert_iterator<std::set<piece_block>>(blocks, blocks.end()));
	std::cout << " verify: " << picked.size() << " " << blocks.size() << std::endl;
	return picked.size() == blocks.size();
}

void print_availability(std::shared_ptr<piece_picker> const& p)
{
	aux::vector<int, piece_index_t> avail;
	p->get_availability(avail);
	std::printf("[ ");
	for (auto i : avail)
		std::printf("%d ", i);
	std::printf("]\n");
}

bool verify_availability(std::shared_ptr<piece_picker> const& p, char const* a)
{
	aux::vector<int, piece_index_t> avail;
	p->get_availability(avail);
	for (auto i = avail.begin(), end(avail.end()); i != end; ++i, ++a)
	{
		if (*a - '0' != *i) return false;
	}
	return true;
}

void print_pick(std::vector<piece_block> const& picked)
{
	for (auto const& p : picked)
	{
		std::cout << "(" << p.piece_index << ", " << p.block_index << ") ";
	}
	std::cout << std::endl;
}

std::vector<piece_block> pick_pieces(std::shared_ptr<piece_picker> const& p
	, char const* availability
	, int num_blocks
	, int prefer_contiguous_blocks
	, torrent_peer* peer_struct_arg
	, picker_options_t const options = piece_picker::rarest_first
	, std::vector<piece_index_t> const& suggested_pieces = empty_vector)
{
	std::vector<piece_block> picked;
	counters pc;
	p->pick_pieces(string2vec(availability), picked
		, num_blocks, prefer_contiguous_blocks, peer_struct_arg
		, options, suggested_pieces, 20, pc);
	print_pick(picked);
	TEST_CHECK(verify_pick(p, picked));
	return picked;
}

std::set<piece_index_t> piece_set(std::vector<piece_block> const& picked)
{
	std::set<piece_index_t> ret;
	for (auto const& b : picked)
		ret.insert(b.piece_index);
	return ret;
}

piece_index_t test_pick(std::shared_ptr<piece_picker> const& p
	, picker_options_t const options = piece_picker::rarest_first)
{
	std::vector<piece_block> picked = pick_pieces(p, "*******", 1, 0, nullptr
		, options, empty_vector);
	if (picked.size() != 1) return piece_index_t(-1);
	return picked[0].piece_index;
}

picker_options_t const options = piece_picker::rarest_first;
counters pc;

} // anonymous namespace

TORRENT_TEST(piece_block)
{
	piece_index_t const zero(0);
	piece_index_t const one(1);

	TEST_CHECK(piece_block(zero, 0) != piece_block(zero, 1));
	TEST_CHECK(piece_block(zero, 0) != piece_block(one, 0));
	TEST_CHECK(!(piece_block(zero, 0) != piece_block(zero, 0)));

	TEST_CHECK(!(piece_block(zero, 0) == piece_block(zero, 1)));
	TEST_CHECK(!(piece_block(zero, 0) == piece_block(one, 0)));
	TEST_CHECK(piece_block(zero, 0) == piece_block(zero, 0));

	TEST_CHECK(!(piece_block(zero, 1) < piece_block(zero, 0)));
	TEST_CHECK(!(piece_block(one, 0) < piece_block(zero, 0)));
	TEST_CHECK(piece_block(zero, 0) < piece_block(zero, 1));
	TEST_CHECK(piece_block(zero, 0) < piece_block(one, 0));
	TEST_CHECK(!(piece_block(zero, 0) < piece_block(zero, 0)));
	TEST_CHECK(!(piece_block(one, 0) < piece_block(one, 0)));
	TEST_CHECK(!(piece_block(zero, 1) < piece_block(zero, 1)));
}

TORRENT_TEST(abort_download_states)
{
	auto p = setup_picker("1111111", "       ", "7110000", "");

	//aborting a block that isn't being downloaded is a no-op
	TEST_CHECK(p->is_requested({3_piece, 0}) == false);
	p->abort_download({3_piece, 0}, tmp_peer);
	p->abort_download({3_piece, 1}, tmp_peer);
	TEST_CHECK(p->is_requested({3_piece, 0}) == false);

	// aborting a block that's downloading
	p->mark_as_downloading({3_piece, 0}, tmp_peer);
	TEST_CHECK(p->is_downloaded({3_piece, 0}) == false);
	p->abort_download({3_piece, 0}, tmp_peer);
	p->abort_download({3_piece, 1}, tmp_peer);
	TEST_CHECK(p->is_downloaded({3_piece, 0}) == false);

	// aborting a block that's finished is a no-op
	p->mark_as_writing({3_piece, 0}, tmp_peer);
	TEST_CHECK(p->is_downloaded({3_piece, 0}) == true);
	p->abort_download({3_piece, 0}, tmp_peer);
	p->abort_download({3_piece, 1}, tmp_peer);
	TEST_CHECK(p->is_downloaded({3_piece, 0}) == true);

	// aborting a block that's written is a no-op
	p->mark_as_finished({3_piece, 0}, tmp_peer);
	TEST_CHECK(p->is_finished({3_piece, 0}) == true);
	p->abort_download({3_piece, 0}, tmp_peer);
	p->abort_download({3_piece, 1}, tmp_peer);
	TEST_CHECK(p->is_finished({3_piece, 0}) == true);
}

TORRENT_TEST(abort_download)
{
	// test abort_download
	auto p = setup_picker("1111111", "       ", "7110000", "");
	auto picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == false);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) != picked.end());

	p->abort_download({0_piece, 0}, tmp_peer);
	picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == false);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) != picked.end());

	p->mark_as_downloading({0_piece, 0}, &tmp1);
	picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == true);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) == picked.end());

	p->abort_download({0_piece, 0}, tmp_peer);
	picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == false);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) != picked.end());

	p->mark_as_downloading({0_piece, 0}, &tmp1);
	p->mark_as_downloading({0_piece, 1}, &tmp1);
	p->abort_download({0_piece, 0}, tmp_peer);
	picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == false);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) != picked.end());

	p->mark_as_downloading({0_piece, 0}, &tmp1);
	p->mark_as_writing({0_piece, 0}, &tmp1);
	p->write_failed({0_piece, 0});
	picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(1_piece, 0)) != picked.end()
		|| std::find(picked.begin(), picked.end(), piece_block(2_piece, 0)) != picked.end());
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) == picked.end());
	p->restore_piece(0_piece);
	picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == false);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) != picked.end());

	p->mark_as_downloading({0_piece, 0}, &tmp1);
	p->mark_as_writing({0_piece, 0}, &tmp1);
	p->mark_as_finished({0_piece, 0}, &tmp1);
	p->abort_download({0_piece, 0}, tmp_peer);
	picked = pick_pieces(p, "*******", blocks_per_piece, 0, tmp_peer
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == false);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) == picked.end());
}

TORRENT_TEST(abort_download2)
{
	auto p = setup_picker("1111111", "       ", "7110000", "");
	piece_picker::downloading_piece st;
	p->mark_as_downloading({0_piece, 0}, &tmp1);
	p->mark_as_finished({0_piece, 1}, nullptr);
	p->piece_info(0_piece, st);
	TEST_EQUAL(st.requested, 1);
	TEST_EQUAL(st.finished, 1);
	p->abort_download({0_piece, 0}, tmp_peer);
	p->piece_info(0_piece, st);
	TEST_EQUAL(st.requested, 0);
	TEST_EQUAL(st.finished, 1);
	auto picked = pick_pieces(p, "*******", blocks_per_piece, 0, nullptr
		, options, empty_vector);
	TEST_CHECK(p->is_requested({0_piece, 0}) == false);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(0_piece, 0)) != picked.end());
}

TORRENT_TEST(get_downloaders)
{
	auto p = setup_picker("1111111", "       ", "7110000", "");

	p->mark_as_downloading({0_piece, 2}, &tmp1);
	p->mark_as_writing({0_piece, 2}, &tmp1);
	p->abort_download({0_piece, 2}, &tmp1);
	p->mark_as_downloading({0_piece, 2}, &tmp2);
	p->mark_as_writing({0_piece, 2}, &tmp2);

	{
		std::vector<torrent_peer*> d = p->get_downloaders(0_piece);
		TEST_EQUAL(d.size(), 4);
		TEST_CHECK(d[0] == nullptr);
		TEST_CHECK(d[1] == nullptr);
		TEST_CHECK(d[2] == &tmp2);
		TEST_CHECK(d[3] == nullptr);
	}

	p->mark_as_downloading({0_piece, 3}, &tmp1);
	p->abort_download({0_piece, 3}, &tmp1);
	p->mark_as_downloading({0_piece, 3}, &tmp2);
	p->mark_as_writing({0_piece, 3}, &tmp2);

	{
		std::vector<torrent_peer*> d = p->get_downloaders(0_piece);

		TEST_EQUAL(d.size(), 4);
		TEST_CHECK(d[0] == nullptr);
		TEST_CHECK(d[1] == nullptr);
		TEST_CHECK(d[2] == &tmp2);
		TEST_CHECK(d[3] == &tmp2);
	}

	// if we ask for downloaders for a piece that's not
	// currently being downloaded, we get zeroes back
	{
		std::vector<torrent_peer*> d = p->get_downloaders(1_piece);

		TEST_EQUAL(d.size(), 4);
		TEST_CHECK(d[0] == nullptr);
		TEST_CHECK(d[1] == nullptr);
		TEST_CHECK(d[2] == nullptr);
		TEST_CHECK(d[3] == nullptr);
	}

// ========================================================

	p = setup_picker("2222", "    ", "", "");

	for (auto i = 0_piece; i < 4_piece; ++i)
		for (int k = 0; k < blocks_per_piece; ++k)
			p->mark_as_downloading(piece_block(i, k), &tmp1);

	p->mark_as_downloading({0_piece, 0}, &tmp2);

	std::printf("num_peers: %d\n", p->num_peers({0_piece, 0}));
	TEST_EQUAL(p->num_peers({0_piece, 0}), 2);

	p->abort_download({0_piece, 0}, &tmp1);

	std::printf("num_peers: %d\n", p->num_peers({0_piece, 0}));
	TEST_EQUAL(p->num_peers({0_piece, 0}), 1);
}

TORRENT_TEST(pick_lowest_availability)
{
	// make sure the block that is picked is from piece 1, since it
	// it is the piece with the lowest availability
	auto p = setup_picker("2223333", "* * *  ", "", "");
	TEST_CHECK(test_pick(p) == 1_piece);
}

TORRENT_TEST(random_pick_at_same_priority)
{
	// make sure pieces with equal priority and availability
	// are picked at random
	std::map<piece_index_t, int> random_prio_pieces;
	for (int i = 0; i < 100; ++i)
	{
		auto p = setup_picker("1111112", "       ", "", "");
		++random_prio_pieces[test_pick(p)];
	}
	TEST_CHECK(random_prio_pieces.size() == 6);
	for (auto i = random_prio_pieces.begin()
		, end(random_prio_pieces.end()); i != end; ++i)
		std::cout << static_cast<int>(i->first) << ": " << i->second << " ";
	std::cout << std::endl;
}

TORRENT_TEST(pick_highest_priority)
{
	// make sure the block that is picked is from piece 5, since it
	// has the highest priority among the available pieces
	auto p = setup_picker("1111111", "       ", "1111121", "");
	TEST_CHECK(test_pick(p) == 5_piece);

	p = setup_picker("1111111", "       ", "1171121", "");
	TEST_CHECK(test_pick(p) == 2_piece);

	p = setup_picker("1111111", "       ", "1131521", "");
	TEST_CHECK(test_pick(p) == 4_piece);
}

TORRENT_TEST(reverse_rarest_first)
{
	auto p = setup_picker("4179253", "       ", "", "");
	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, &peer_struct
		, piece_picker::rarest_first | piece_picker::reverse, empty_vector);
	int expected_common_pieces[] = {3, 2, 5, 0, 6, 4, 1};
	for (int i = 0; i < int(picked.size()); ++i)
	{
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(
			expected_common_pieces[i / blocks_per_piece])
			, i % blocks_per_piece));
	}

	// piece 3 should NOT be prioritized since it's a partial, and not
	// reversed. Reversed partials are considered reversed
	p = setup_picker("1122111", "       ", "3333333", "   1   ");
	TEST_CHECK(test_pick(p, piece_picker::rarest_first | piece_picker::reverse)
		== 2_piece);
}

TORRENT_TEST(pick_whole_pieces)
{
	// make sure the 4 blocks are picked from the same piece if
	// whole pieces are preferred. Priority and availability is more
	// important. Piece 1 has the lowest availability even though
	// it is not a whole piece
	auto p = setup_picker("2212222", "       ", "1111111", "1023460");
	auto picked = pick_pieces(p, "****** ", 1, blocks_per_piece
		, &peer_struct, options, empty_vector);
	TEST_EQUAL(int(picked.size()), 3);
	for (int i = 0; i < blocks_per_piece && i < int(picked.size()); ++i)
		TEST_EQUAL(picked[std::size_t(i)].piece_index, 2_piece);

	p = setup_picker("1111111", "       ", "1111111", "");
	picked = pick_pieces(p, "****** ", 1, blocks_per_piece
		, &peer_struct, options, empty_vector);
	TEST_EQUAL(int(picked.size()), blocks_per_piece);
	for (int i = 0; i < blocks_per_piece && i < int(picked.size()); ++i)
		TEST_EQUAL(picked[std::size_t(i)].block_index, i);

	p = setup_picker("2221222", "       ", "", "");
	picked = pick_pieces(p, "*******", 1, 7 * blocks_per_piece
		, &peer_struct, options, empty_vector);
	TEST_EQUAL(int(picked.size()), 7 * blocks_per_piece);
	for (int i = 0; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(i / blocks_per_piece)
			, i % blocks_per_piece));
}

TORRENT_TEST(distributed_copies)
{
	// test the distributed copies function. It should include ourself
	// in the availability. i.e. piece 0 has availability 2.
	// there are 2 pieces with availability 2 and 5 with availability 3
	auto p = setup_picker("1233333", "*      ", "", "");
	auto dc = p->distributed_copies();
	TEST_CHECK(dc == std::make_pair(2, 5000 / 7));
}

TORRENT_TEST(filtered_pieces)
{
	// make sure filtered pieces are ignored
	auto p = setup_picker("1111111", "       ", "0010000", "");
	TEST_CHECK(test_pick(p, piece_picker::rarest_first) == 2_piece);
	TEST_CHECK(test_pick(p, piece_picker::rarest_first | piece_picker::reverse) == 2_piece);
	TEST_CHECK(test_pick(p, piece_picker::sequential) == 2_piece);
	TEST_CHECK(test_pick(p, piece_picker::sequential | piece_picker::reverse) == 2_piece);
}

TORRENT_TEST(we_dont_have)
{
	// make sure we_dont_have works
	auto p = setup_picker("1111111", "*******", "0100000", "");
	TEST_CHECK(p->is_piece_flushed(1_piece));
	TEST_CHECK(p->is_piece_flushed(2_piece));
	p->we_dont_have(1_piece);
	p->we_dont_have(2_piece);
	TEST_CHECK(!p->is_piece_flushed(1_piece));
	TEST_CHECK(!p->is_piece_flushed(2_piece));
	auto picked = pick_pieces(p, "*** ** ", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front().piece_index == 1_piece);
}

TORRENT_TEST(dec_refcount_split_seed)
{
	// make sure we can split m_seed when removing a refcount
	auto p = setup_picker("0000000", "       ", "0000000", "");
	p->inc_refcount_all(nullptr);

	aux::vector<int, piece_index_t> avail;
	p->get_availability(avail);
	TEST_EQUAL(avail.size(), 7);
	TEST_CHECK(avail[0_piece] != 0);
	TEST_CHECK(avail[1_piece] != 0);
	TEST_CHECK(avail[2_piece] != 0);
	TEST_CHECK(avail[3_piece] != 0);
	TEST_CHECK(avail[4_piece] != 0);

	p->dec_refcount(3_piece, nullptr);

	p->get_availability(avail);
	TEST_EQUAL(avail.size(), 7);

	TEST_CHECK(avail[0_piece] != 0);
	TEST_CHECK(avail[1_piece] != 0);
	TEST_CHECK(avail[2_piece] != 0);
	TEST_CHECK(avail[3_piece] == 0);
	TEST_CHECK(avail[4_piece] != 0);
}

TORRENT_TEST(resize)
{
	// make sure init preserves priorities
	auto p = setup_picker("1111111", "       ", "1111111", "");
	p->set_pad_bytes(0_piece, 10);
	p->set_pad_bytes(2_piece, 20);

	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->want().pad_bytes, 30);
	TEST_EQUAL(p->have_want().num_pieces, 0);
	TEST_EQUAL(p->have_want().pad_bytes, 0);
	TEST_EQUAL(p->have().num_pieces, 0);
	TEST_EQUAL(p->have().pad_bytes, 0);

	p->set_piece_priority(0_piece, dont_download);
	TEST_EQUAL(p->want().num_pieces, 6);
	TEST_EQUAL(p->want().pad_bytes, 20);
	TEST_EQUAL(p->have_want().num_pieces, 0);
	TEST_EQUAL(p->have_want().pad_bytes, 0);
	TEST_EQUAL(p->have().num_pieces, 0);
	TEST_EQUAL(p->have().pad_bytes, 0);

	p->piece_flushed(0_piece);

	TEST_EQUAL(p->want().num_pieces, 6);
	TEST_EQUAL(p->want().pad_bytes, 20);
	TEST_EQUAL(p->have_want().num_pieces, 0);
	TEST_EQUAL(p->have_want().pad_bytes, 0);
	TEST_EQUAL(p->have().num_pieces, 1);
	TEST_EQUAL(p->have().pad_bytes, 10);

	p->resize(28 * default_piece_size, default_piece_size);

	// the piece priority is expected to be preserved
	TEST_EQUAL(p->piece_priority(0_piece), dont_download);

	TEST_EQUAL(p->want().num_pieces, 28 - 1);
	TEST_EQUAL(p->want().pad_bytes, 20);
	TEST_EQUAL(p->have_want().num_pieces, 0);
	TEST_EQUAL(p->have_want().pad_bytes, 0);
	TEST_EQUAL(p->have().num_pieces, 0);
	TEST_EQUAL(p->have().pad_bytes, 0);
}

TORRENT_TEST(we_have_all)
{
	auto p = setup_picker("0123111", "  ** * ", "1234567", " 1234");

	p->we_have_all();

	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->want().pad_bytes, 0);
	TEST_EQUAL(p->want().last_piece, true);

	TEST_EQUAL(p->have_want().num_pieces, 7);
	TEST_EQUAL(p->have_want().pad_bytes, 0);
	TEST_EQUAL(p->have_want().last_piece, true);

	TEST_EQUAL(p->have().num_pieces, 7);
	TEST_EQUAL(p->have().pad_bytes, 0);
	TEST_EQUAL(p->have().last_piece, true);
}

TORRENT_TEST(dont_pick_requested_blocks)
{
	// make sure requested blocks aren't picked
	auto p = setup_picker("1111111", "       ", "", "");
	auto picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	piece_block first = picked.front();
	p->mark_as_downloading(picked.front(), &peer_struct);
	TEST_CHECK(p->num_peers(picked.front()) == 1);
	picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front() != first);
}

TORRENT_TEST(downloading_piece_priority)
{
	// make sure downloading pieces have higher priority
	auto p = setup_picker("1111111", "       ", "", "");
	auto picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	auto first = picked.front();
	p->mark_as_downloading(picked.front(), &peer_struct);
	TEST_CHECK(p->num_peers(picked.front()) == 1);
	picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front() != first);
	TEST_CHECK(picked.front().piece_index == first.piece_index);
}

TORRENT_TEST(partial_piece_order_rarest_first)
{
	// when we're prioritizing partial pieces, make sure to first pick the
	// rarest of them. The blocks in this test are:
	// 0: [    ] avail: 1
	// 1: [x   ] avail: 1
	// 2: [xx  ] avail: 1
	// 3: [xxx ] avail: 2
	// 4: [    ] avail: 1
	// 5: [    ] avail: 1
	// 6: [xxxx] avail: 1
	// piece 6 does not have any blocks left to pick, even though piece 3 only
	// has a single block left before it completes, it is less rare than piece
	// 2. Piece 2 is the best pick in this case.
	auto p = setup_picker("1112111", "       ", "", "013700f");
	auto picked = pick_pieces(p, "*******", 1, 0, nullptr
		, options | piece_picker::prioritize_partials, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front() == piece_block(2_piece, 2)
		|| picked.front() == piece_block(2_piece, 3));
}

TORRENT_TEST(partial_piece_order_most_complete)
{
	// as a tie breaker, make sure downloading pieces closer to completion have
	// higher priority. piece 3 is only 1 block from being completed, and should
	// be picked
	auto p = setup_picker("1111111", "       ", "", "013700f");
	auto picked = pick_pieces(p, "*******", 1, 0, nullptr
		, options | piece_picker::prioritize_partials, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front() == piece_block(3_piece, 3));
}

TORRENT_TEST(partial_piece_order_filters_ineligible)
{
	// pieces 0 and 1 rank ahead of piece 2, but the peer does not have them
	auto p = setup_picker("1234", "    ", "", "1111");
	auto picked = pick_pieces(
		p, "  **", 1, 0, nullptr, options | piece_picker::prioritize_partials, empty_vector);
	TEST_EQUAL(picked.size(), 1);
	TEST_EQUAL(picked.front().piece_index, 2_piece);
}

TORRENT_TEST(partial_piece_order_equal_rank)
{
	// Equivalent partials may be visited in any order, but one piece should be
	// exhausted before moving to the next one. Four requested blocks out of
	// 48 free blocks exercise the heap path.
	auto p = setup_picker("1111111111111111", "                ", "", "1111111111111111");
	auto picked = pick_pieces(p,
		"****************",
		4,
		0,
		nullptr,
		options | piece_picker::prioritize_partials,
		empty_vector);
	TEST_EQUAL(picked.size(), 4);

	piece_index_t const first_piece = picked.front().piece_index;
	TEST_EQUAL(picked[1].piece_index, first_piece);
	TEST_EQUAL(picked[2].piece_index, first_piece);
	TEST_CHECK(picked[3].piece_index != first_piece);

	std::set<piece_index_t> pieces;
	for (piece_block const block : picked)
	{
		pieces.insert(block.piece_index);
		TEST_CHECK(block.block_index > 0);
	}
	TEST_EQUAL(pieces.size(), 2);
}

TORRENT_TEST(partial_piece_order_heap_multiple_pops)
{
	// Seven requested blocks are less than a tenth of the 72 free blocks, so
	// this traverses three heap roots. The first three partials have unique
	// availability ranks; identity among the equivalent remaining ties is
	// intentionally unspecified.
	std::string const availability = "123" + std::string(21, '9');
	std::string const empty(24, ' ');
	std::string const partials(24, '1');
	std::string const peer_pieces(24, '*');
	auto p = setup_picker(availability.c_str(), empty.c_str(), "", partials.c_str());
	auto const picked = pick_pieces(p,
		peer_pieces.c_str(),
		7,
		0,
		nullptr,
		options | piece_picker::prioritize_partials,
		empty_vector);
	TEST_EQUAL(picked.size(), 7);

	for (int i = 0; i < 3; ++i)
		TEST_EQUAL(picked[std::size_t(i)].piece_index, 0_piece);
	for (int i = 3; i < 6; ++i)
		TEST_EQUAL(picked[std::size_t(i)].piece_index, 1_piece);
	TEST_EQUAL(picked[6].piece_index, 2_piece);
}

TORRENT_TEST(partial_piece_order_locked)
{
	// The rarest partial is locked. A small request must skip it and keep
	// consuming the remaining partials in rarest-first order.
	std::string const availability = "123" + std::string(29, '9');
	std::string const empty(32, ' ');
	std::string const partials(32, '1');
	std::string const peer_pieces(32, '*');
	auto p = setup_picker(availability.c_str(), empty.c_str(), "", partials.c_str());
	p->lock_piece(0_piece);
	auto const picked = pick_pieces(p,
		peer_pieces.c_str(),
		4,
		0,
		nullptr,
		options | piece_picker::prioritize_partials,
		empty_vector);
	TEST_EQUAL(picked.size(), 4);
	if (picked.size() != 4)
		return;

	for (int i = 0; i < 3; ++i)
		TEST_EQUAL(picked[std::size_t(i)].piece_index, 1_piece);
	TEST_EQUAL(picked[3].piece_index, 2_piece);
}

TORRENT_TEST(partial_piece_order_backup)
{
	// Requesting whole pieces from a different peer turns partial-piece blocks
	// into backups. The best-ranked partial should still supply that backup.
	auto p = setup_picker("2314", "    ", "", "");
	for (piece_index_t piece : {0_piece, 1_piece, 2_piece, 3_piece})
		p->mark_as_downloading(piece_block(piece, 0), &tmp1);

	auto picked = pick_pieces(p,
		"****",
		1,
		blocks_per_piece,
		&peer_struct,
		options | piece_picker::prioritize_partials,
		empty_vector);
	TEST_EQUAL(picked.size(), 1);
	TEST_EQUAL(picked.front().piece_index, 2_piece);
	TEST_CHECK(picked.front().block_index > 0);
}

TORRENT_TEST(partial_piece_order_sequential)
{
	// if we don't use rarest first when we prioritize partials, but instead use
	// sequential order, make sure we pick the right one
	auto p = setup_picker("1111111", "       ", "", "013700f");
	auto picked = pick_pieces(p, "*******", 1, 0, nullptr
		, piece_picker::sequential | piece_picker::prioritize_partials, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front() == piece_block(1_piece, 1)
		|| picked.front() == piece_block(1_piece, 2)
		|| picked.front() == piece_block(1_piece, 3));
}

TORRENT_TEST(random_picking_downloading_piece)
{
	// make sure the random piece picker can still pick partial pieces
	auto p = setup_picker("1111111", "       ", "", "013700f");
	auto picked = pick_pieces(p, " ***  *", 1, 0, nullptr
		, {}, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front() == piece_block(1_piece, 1)
		|| picked.front() == piece_block(2_piece, 2)
		|| picked.front() == piece_block(3_piece, 3));
}

TORRENT_TEST(random_picking_downloading_piece_prefer_contiguous)
{
	// make sure the random piece picker can still pick partial pieces
	// even when prefer_contiguous_blocks is set
	auto p = setup_picker("1111111", "       ", "", "013700f");
	auto picked = pick_pieces(p, " ***  *", 1, 4, nullptr
		, {}, empty_vector);
	TEST_CHECK(int(picked.size()) > 0);
	TEST_CHECK(picked.front() == piece_block(1_piece, 1)
		|| picked.front() == piece_block(2_piece, 2)
		|| picked.front() == piece_block(3_piece, 3));
}

TORRENT_TEST(random_picking_prefer_contiguous_overshoot)
{
	// random picking with a prefer-contiguous count that isn't a multiple of
	// blocks per piece, so expanding to whole pieces picks more contiguous
	// blocks than preferred. The pick should still stop at the requested
	// number of blocks
	auto const p = setup_picker("1111111", "       ", "", "");
	auto const picked = pick_pieces(
		p, "*******", 2 * blocks_per_piece + 1, blocks_per_piece + 1, nullptr, {}, empty_vector);
	TEST_EQUAL(int(picked.size()), 2 * blocks_per_piece + 1);
}

TORRENT_TEST(prefer_contiguous_no_duplicates)
{
	// this exercises the case where we expand a piece that we selected (since
	// prefer contiguous is 8), but still want to pick more pieces afterwards.
	// We make sure we don't pick any of the pieces we expanded into
	auto p = setup_picker("1111111", "       ", "", "");
	auto picked = pick_pieces(p, " ***   ", 32, 8, nullptr
		, piece_picker::rarest_first, empty_vector);
	TEST_EQUAL(int(picked.size()), 3 * blocks_per_piece);
	print_pick(picked);
	TEST_CHECK(verify_pick(p, picked, true));
}

TORRENT_TEST(prefer_contiguous_suggested)
{
	// this exercises the case where we expand a piece that we selected (since
	// prefer contiguous > 0) but need to ignore the suggested piece, since it
	// was picked first
	auto p = setup_picker("1111111", "       ", "", "");
	std::vector<piece_index_t> const suggested_pieces = { 3_piece };
	auto picked = pick_pieces(p, " ***   ", 32, 32, nullptr
		, piece_picker::rarest_first, suggested_pieces);

	TEST_EQUAL(int(picked.size()), 3 * blocks_per_piece);
	print_pick(picked);
	TEST_CHECK(verify_pick(p, picked, true));
}

TORRENT_TEST(sequential_download)
{
	// test sequential download
	auto p = setup_picker("7654321", "       ", "", "");
	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr
		, piece_picker::sequential, empty_vector);
	TEST_CHECK(int(picked.size()) == 7 * blocks_per_piece);
	for (int i = 0; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(i / blocks_per_piece)
			, i % blocks_per_piece));
}

TORRENT_TEST(sequential_range_download)
{
	// test sequential range download
	auto p = setup_picker("7654321", "       ", "", "");
	p->set_sequential_range(piece_index_t(1), piece_index_t(5));
	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr
		, piece_picker::sequential, empty_vector);
	TEST_CHECK(int(picked.size()) == 7 * blocks_per_piece);
	for (int i = 0; i < 5 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t((i + (1 * blocks_per_piece)) / blocks_per_piece)
			, i % blocks_per_piece));
	for (int i = 5 * blocks_per_piece; i < 6 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(6), i % blocks_per_piece));
	for (int i = 6 * blocks_per_piece; i < 7 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(0), i % blocks_per_piece));
	for (piece_index_t i(1); i < piece_index_t(6); ++i)
		p->piece_flushed(i);
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
	p->piece_flushed(piece_index_t(0));
	p->piece_flushed(piece_index_t(6));
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(reverse_sequential_download)
{
	// test reverse sequential download
	auto p = setup_picker("7654321", "       ", "", "");
	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr
		, piece_picker::sequential | piece_picker::reverse, empty_vector);
	TEST_CHECK(int(picked.size()) == 7 * blocks_per_piece);
	for (int i = 0; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(6 - (i / blocks_per_piece))
			, i % blocks_per_piece));
}

TORRENT_TEST(reverse_sequential_range_download)
{
	// test reverse sequential range download
	auto p = setup_picker("7654321", "       ", "", "");
	p->set_sequential_range(piece_index_t(1), piece_index_t(5));
	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr
		, piece_picker::sequential | piece_picker::reverse, empty_vector);
	TEST_CHECK(int(picked.size()) == 7 * blocks_per_piece);
	for (int i = 0; i < 5 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(6 - ((i + (1 * blocks_per_piece)) / blocks_per_piece))
			, i % blocks_per_piece));
	for (int i = 5 * blocks_per_piece; i < 6 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(0), i % blocks_per_piece));
	for (int i = 6 * blocks_per_piece; i < 7 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(6), i % blocks_per_piece));
	for (piece_index_t i(1); i < piece_index_t(6); ++i)
		p->piece_flushed(i);
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
	p->piece_flushed(piece_index_t(0));
	p->piece_flushed(piece_index_t(6));
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(priority_sequential_download)
{
	// test priority sequential download
	auto p = setup_picker("7654321", "       ", "1117071", "");
	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr
		, piece_picker::sequential, empty_vector);

	// the piece with priority 0 was not picked, everything else should
	// be picked
	TEST_EQUAL(int(picked.size()), 6 * blocks_per_piece);

	// the first two pieces picked should be 3 and 5 since those have priority 7
	for (int i = 0; i < 2 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)].piece_index == 3_piece || picked[std::size_t(i)].piece_index == 5_piece);

	int expected[] = {-1, -1, 0, 1, 2, 6};
	for (int i = 2 * blocks_per_piece; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(expected[i / blocks_per_piece]), i % blocks_per_piece));
}

TORRENT_TEST(priority_sequential_range_download)
{
	// test priority sequential range download
	auto p = setup_picker("7654321", "       ", "1117071", "");
	p->set_sequential_range(piece_index_t(1), piece_index_t(5));
	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr
		, piece_picker::sequential, empty_vector);

	// the piece with priority 0 was not picked, everything else should
	// be picked
	TEST_EQUAL(int(picked.size()), 6 * blocks_per_piece);

	// the first two pieces picked should be 3 and 5 since those have priority 7
	for (int i = 0; i < 2 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)].piece_index == piece_index_t(3) || picked[std::size_t(i)].piece_index == piece_index_t(5));

	int expected[] = { -1, -1, 1, 2};
	for (int i = 2 * blocks_per_piece; i < 4 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(expected[i / blocks_per_piece]), i % blocks_per_piece));
	for (int i = 4 * blocks_per_piece; i < 5 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(6), i % blocks_per_piece));
	for (int i = 5 * blocks_per_piece; i < 6 * blocks_per_piece; ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(0), i % blocks_per_piece));
	for (piece_index_t i(1); i < piece_index_t(6); ++i)
		p->piece_flushed(i);
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
	p->piece_flushed(piece_index_t(0));
	p->piece_flushed(piece_index_t(6));
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(cursors_sweep_up_we_have)
{
	// sweep up, piece_flushed()
	auto p = setup_picker("7654321", "       ", "", "");
	for (auto i = 0_piece; i < 7_piece; ++i)
	{
		TEST_EQUAL(p->cursor(), i);
		TEST_EQUAL(p->reverse_cursor(), 7_piece);
		p->piece_flushed(i);
	}
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
	TEST_EQUAL(p->cursor(), 7_piece);
	TEST_EQUAL(p->reverse_cursor(), 0_piece);
}

TORRENT_TEST(cursors_sweep_up_set_piece_priority)
{
	// sweep up, set_piece_priority()
	auto p = setup_picker("7654321", "       ", "", "");
	for (auto i = 0_piece; i < 7_piece; ++i)
	{
		TEST_EQUAL(p->cursor(), i);
		TEST_EQUAL(p->reverse_cursor(), 7_piece);
		p->set_piece_priority(i, dont_download);
	}
	TEST_CHECK(p->is_finished());
	TEST_CHECK(!p->is_seeding());
	TEST_EQUAL(p->cursor(), 7_piece);
	TEST_EQUAL(p->reverse_cursor(), 0_piece);
}

TORRENT_TEST(cursors_sweep_down_we_have)
{
	// sweep down, piece_flushed()
	auto p = setup_picker("7654321", "       ", "", "");
	for (auto i = 6_piece; i >= 0_piece; --i)
	{
		TEST_EQUAL(p->cursor(), 0_piece);
		TEST_EQUAL(p->reverse_cursor(), next(i));
		p->piece_flushed(i);
	}
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
	TEST_EQUAL(p->cursor(), 7_piece);
	TEST_EQUAL(p->reverse_cursor(), 0_piece);
}

TORRENT_TEST(cursors_sweep_down_set_piece_priority)
{
	// sweep down, set_piece_priority()
	auto p = setup_picker("7654321", "       ", "", "");
	for (auto i = 6_piece; i >= 0_piece; --i)
	{
		TEST_EQUAL(p->cursor(), 0_piece);
		TEST_EQUAL(p->reverse_cursor(), next(i));
		p->set_piece_priority(i, dont_download);
	}
	TEST_CHECK(p->is_finished());
	TEST_CHECK(!p->is_seeding());
	TEST_EQUAL(p->cursor(), 7_piece);
	TEST_EQUAL(p->reverse_cursor(), 0_piece);
}

TORRENT_TEST(cursors_sweep_in_set_priority)
{
	// sweep in, set_piece_priority()
	auto p = setup_picker("7654321", "       ", "", "");
	for (piece_index_t left(0), right(6); left <= 3_piece
		&& right >= 3_piece; ++left, --right)
	{
		TEST_EQUAL(p->cursor(), left);
		TEST_EQUAL(p->reverse_cursor(), next(right));
		p->set_piece_priority(left, dont_download);
		p->set_piece_priority(right, dont_download);
	}
	TEST_CHECK(p->is_finished());
	TEST_CHECK(!p->is_seeding());
	TEST_EQUAL(p->cursor(), 7_piece);
	TEST_EQUAL(p->reverse_cursor(), 0_piece);
}

TORRENT_TEST(cursors_sweep_in_we_have)
{
	// sweep in, piece_flushed()
	auto p = setup_picker("7654321", "       ", "", "");
	for (piece_index_t left(0), right(6); left <= 3_piece
		&& right >= 3_piece; ++left, --right)
	{
		TEST_EQUAL(p->cursor(), left);
		TEST_EQUAL(p->reverse_cursor(), next(right));
		p->piece_flushed(left);
		p->piece_flushed(right);
	}
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
	TEST_EQUAL(p->cursor(), 7_piece);
	TEST_EQUAL(p->reverse_cursor(), 0_piece);
}

TORRENT_TEST(cursors_sweep_up_seq_range_we_have)
{
	auto p = setup_picker("7654321", "       ", "", "");
	TEST_CHECK(!p->is_finished());
	TEST_CHECK(!p->is_seeding());
	TEST_EQUAL(p->cursor(), piece_index_t(0));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(7));
	p->set_sequential_range(piece_index_t(1), piece_index_t(5));
	for (piece_index_t i(1); i < piece_index_t(6); ++i)
	{
		TEST_EQUAL(p->cursor(), piece_index_t(i));
		TEST_EQUAL(p->reverse_cursor(), piece_index_t(6));
		p->piece_flushed(i);
	}
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
	p->piece_flushed(piece_index_t(0));
	p->piece_flushed(piece_index_t(6));
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(cursors_sweep_down_seq_range_we_have)
{
	auto p = setup_picker("7654321", "       ", "", "");
	TEST_CHECK(!p->is_finished());
	TEST_CHECK(!p->is_seeding());
	TEST_EQUAL(p->cursor(), piece_index_t(0));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(7));
	p->set_sequential_range(piece_index_t(1), piece_index_t(5));
	for (piece_index_t i(5); i >= piece_index_t(1); --i)
	{
		TEST_EQUAL(p->cursor(), piece_index_t(1));
		TEST_EQUAL(p->reverse_cursor(), next(i));
		p->piece_flushed(i);
	}
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
	p->piece_flushed(piece_index_t(0));
	p->piece_flushed(piece_index_t(6));
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(cursors_sweep_in_seq_range_we_have)
{
	auto p = setup_picker("7654321", "       ", "", "");
	TEST_CHECK(!p->is_finished());
	TEST_CHECK(!p->is_seeding());
	TEST_EQUAL(p->cursor(), piece_index_t(0));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(7));
	p->set_sequential_range(piece_index_t(1), piece_index_t(5));
	for (piece_index_t left(1), right(5); left <= right; ++left, --right)
	{
		TEST_EQUAL(p->cursor(), left);
		TEST_EQUAL(p->reverse_cursor(), next(right));
		p->piece_flushed(left);
		p->piece_flushed(right);
	}
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
	p->piece_flushed(piece_index_t(0));
	p->piece_flushed(piece_index_t(6));
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(cursors_we_have_test_end_state_seq_range)
{
	auto p = setup_picker("7654321", "*******", "", "");
	TEST_CHECK(p->is_finished());
	TEST_CHECK(p->is_seeding());
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
	p->set_sequential_range(piece_index_t(1), piece_index_t(5));
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
}

TORRENT_TEST(cursors)
{
	// test cursors
	auto p = setup_picker("7654321", "       ", "", "");
	TEST_EQUAL(p->cursor(), 0_piece);
	TEST_EQUAL(p->reverse_cursor(), 7_piece);
	p->piece_flushed(1_piece);
	TEST_EQUAL(p->cursor(), 0_piece);
	TEST_EQUAL(p->reverse_cursor(), 7_piece);
	p->piece_flushed(0_piece);
	TEST_EQUAL(p->cursor(), 2_piece);
	TEST_EQUAL(p->reverse_cursor(), 7_piece);
	p->piece_flushed(5_piece);
	TEST_EQUAL(p->cursor(), 2_piece);
	TEST_EQUAL(p->reverse_cursor(), 7_piece);
	p->piece_flushed(6_piece);
	TEST_EQUAL(p->cursor(), 2_piece);
	TEST_EQUAL(p->reverse_cursor(), 5_piece);
	p->piece_flushed(4_piece);
	p->piece_flushed(3_piece);
	p->piece_flushed(2_piece);
	TEST_EQUAL(p->cursor(), 7_piece);
	TEST_EQUAL(p->reverse_cursor(), 0_piece);

	p = setup_picker("7654321", "       ", "", "");
	TEST_EQUAL(p->cursor(), piece_index_t(0));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(7));
	p->set_piece_priority(piece_index_t(1), dont_download);
	TEST_EQUAL(p->cursor(), piece_index_t(0));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(7));
	p->set_piece_priority(piece_index_t(0), dont_download);
	TEST_EQUAL(p->cursor(), piece_index_t(2));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(7));
	p->set_piece_priority(piece_index_t(5), dont_download);
	TEST_EQUAL(p->cursor(), piece_index_t(2));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(7));
	p->set_piece_priority(piece_index_t(6), dont_download);
	TEST_EQUAL(p->cursor(), piece_index_t(2));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(5));
	p->set_piece_priority(piece_index_t(4), dont_download);
	p->set_piece_priority(piece_index_t(3), dont_download);
	p->set_piece_priority(piece_index_t(2), dont_download);
	TEST_EQUAL(p->cursor(), piece_index_t(7));
	TEST_EQUAL(p->reverse_cursor(), piece_index_t(0));
}

TORRENT_TEST(piece_priorities)
{
	// test piece priorities
	auto p = setup_picker("5555555", "       ", "7654321", "");
	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->have_want().num_pieces, 0);
	p->set_piece_priority(0_piece, dont_download);
	TEST_EQUAL(p->want().num_pieces, 6);
	TEST_EQUAL(p->have_want().num_pieces, 0);
	p->mark_as_finished({0_piece, 0}, nullptr);
	p->piece_flushed(0_piece);
	TEST_EQUAL(p->want().num_pieces, 6);
	TEST_EQUAL(p->have_want().num_pieces, 0);
	TEST_EQUAL(p->have().num_pieces, 1);

	p->we_dont_have(0_piece);
	p->set_piece_priority(0_piece, top_priority);

	auto picked = pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr
		, options, empty_vector);
	TEST_CHECK(int(picked.size()) == 7 * blocks_per_piece);

	for (int i = 0; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(piece_index_t(i / blocks_per_piece), i % blocks_per_piece));

	// test changing priority on a piece we have
	p->piece_flushed(0_piece);
	p->set_piece_priority(0_piece, dont_download);
	p->set_piece_priority(0_piece, low_priority);
	p->set_piece_priority(0_piece, dont_download);

	std::vector<download_priority_t> prios;
	p->piece_priorities(prios);
	TEST_CHECK(prios.size() == 7);
	std::vector<download_priority_t> const prio_comp{0_pri, 6_pri, 5_pri, 4_pri, 3_pri, 2_pri, 1_pri};
	TEST_CHECK(prios == prio_comp);
}

TORRENT_TEST(restore_piece)
{
	// test restore_piece
	auto p = setup_picker("1234567", "       ", "", "");
	p->mark_as_finished({0_piece, 0}, nullptr);
	p->mark_as_finished({0_piece, 1}, nullptr);
	p->mark_as_finished({0_piece, 2}, nullptr);
	p->mark_as_finished({0_piece, 3}, nullptr);

	auto picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) >= 1);
	TEST_CHECK(picked.front().piece_index == 1_piece);

	p->restore_piece(0_piece);
	picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) >= 1);
	TEST_CHECK(picked.front().piece_index == 0_piece);

	p->mark_as_finished({0_piece, 0}, nullptr);
	p->mark_as_finished({0_piece, 1}, nullptr);
	p->mark_as_finished({0_piece, 2}, nullptr);
	p->mark_as_finished({0_piece, 3}, nullptr);
	p->set_piece_priority(0_piece, dont_download);

	picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) >= 1);
	TEST_CHECK(picked.front().piece_index == 1_piece);

	p->restore_piece(0_piece);
	picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) >= 1);
	TEST_CHECK(picked.front().piece_index == 1_piece);

	p->set_piece_priority(0_piece, top_priority);
	picked = pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) >= 1);
	TEST_CHECK(picked.front().piece_index == 0_piece);
}

TORRENT_TEST(restore_piece_finished_blocks)
{
	// test restore_piece with a list of blocks to reset, not the whole piece
	auto p = setup_picker("1234567", "       ", "", "");
	p->mark_as_finished({0_piece, 0}, nullptr);
	p->mark_as_finished({0_piece, 1}, nullptr);
	p->mark_as_finished({0_piece, 2}, nullptr);
	p->mark_as_finished({0_piece, 3}, nullptr);

	TEST_CHECK(p->is_finished(piece_block(0_piece, 0)));
	TEST_CHECK(p->is_finished(piece_block(0_piece, 1)));
	TEST_CHECK(p->is_finished(piece_block(0_piece, 2)));
	TEST_CHECK(p->is_finished(piece_block(0_piece, 3)));

	{
		auto const dl = p->get_download_queue();
		TEST_EQUAL(dl.size(), 1);
		auto const blocks = p->blocks_for_piece(dl[0]);
		TEST_EQUAL(blocks[0].state, piece_picker::block_info::state_finished);
		TEST_EQUAL(blocks[1].state, piece_picker::block_info::state_finished);
		TEST_EQUAL(blocks[2].state, piece_picker::block_info::state_finished);
		TEST_EQUAL(blocks[3].state, piece_picker::block_info::state_finished);
	}

	// this should only restore block 1 and 2
	p->restore_piece(0_piece, std::vector<int>{1, 2});

	TEST_CHECK(p->is_finished(piece_block(0_piece, 0)));
	TEST_CHECK(!p->is_finished(piece_block(0_piece, 1)));
	TEST_CHECK(!p->is_finished(piece_block(0_piece, 2)));
	TEST_CHECK(p->is_finished(piece_block(0_piece, 3)));

	{
		auto const dl = p->get_download_queue();
		TEST_EQUAL(dl.size(), 1);
		auto const blocks = p->blocks_for_piece(dl[0]);
		TEST_EQUAL(blocks[0].state, piece_picker::block_info::state_finished);
		TEST_EQUAL(blocks[1].state, piece_picker::block_info::state_none);
		TEST_EQUAL(blocks[2].state, piece_picker::block_info::state_none);
		TEST_EQUAL(blocks[3].state, piece_picker::block_info::state_finished);
	}
}

TORRENT_TEST(restore_piece_downloading_blocks)
{
	// test restore_piece with a list of blocks to reset, not the whole piece
	auto p = setup_picker("1234567", "       ", "", "");
	p->mark_as_writing({0_piece, 0}, nullptr);
	p->mark_as_writing({0_piece, 1}, nullptr);
	p->mark_as_writing({0_piece, 2}, nullptr);
	p->mark_as_writing({0_piece, 3}, nullptr);

	TEST_CHECK(p->is_downloaded(piece_block(0_piece, 0)));
	TEST_CHECK(p->is_downloaded(piece_block(0_piece, 1)));
	TEST_CHECK(p->is_downloaded(piece_block(0_piece, 2)));
	TEST_CHECK(p->is_downloaded(piece_block(0_piece, 3)));

	{
		auto const dl = p->get_download_queue();
		TEST_EQUAL(dl.size(), 1);
		auto const blocks = p->blocks_for_piece(dl[0]);
		TEST_EQUAL(blocks[0].state, piece_picker::block_info::state_writing);
		TEST_EQUAL(blocks[1].state, piece_picker::block_info::state_writing);
		TEST_EQUAL(blocks[2].state, piece_picker::block_info::state_writing);
		TEST_EQUAL(blocks[3].state, piece_picker::block_info::state_writing);
	}

	// this should only restore block 1 and 2
	p->restore_piece(0_piece, std::vector<int>{1, 2});

	TEST_CHECK(p->is_downloaded(piece_block(0_piece, 0)));
	TEST_CHECK(!p->is_downloaded(piece_block(0_piece, 1)));
	TEST_CHECK(!p->is_downloaded(piece_block(0_piece, 2)));
	TEST_CHECK(p->is_downloaded(piece_block(0_piece, 3)));

	{
		auto const dl = p->get_download_queue();
		TEST_EQUAL(dl.size(), 1);
		auto const blocks = p->blocks_for_piece(dl[0]);
		TEST_EQUAL(blocks[0].state, piece_picker::block_info::state_writing);
		TEST_EQUAL(blocks[1].state, piece_picker::block_info::state_none);
		TEST_EQUAL(blocks[2].state, piece_picker::block_info::state_none);
		TEST_EQUAL(blocks[3].state, piece_picker::block_info::state_writing);
	}
}

TORRENT_TEST(random_pick)
{
	// test random mode
	auto p = setup_picker("1234567", "       ", "1111122", "");
	std::set<piece_index_t> random_pieces;
	for (int i = 0; i < 100; ++i)
		random_pieces.insert(test_pick(p, {}));
	TEST_CHECK(random_pieces.size() == 7);

	random_pieces.clear();
	for (int i = 0; i < 7; ++i)
	{
		piece_index_t const piece = test_pick(p, {});
		p->piece_flushed(piece);
		random_pieces.insert(piece);
	}
	TEST_CHECK(random_pieces.size() == 7);
}

TORRENT_TEST(picking_downloading_blocks)
{
	// make sure the piece picker will pick pieces that
	// are already requested from other peers if it has to
	auto p = setup_picker("1111111", "       ", "", "");
	p->mark_as_downloading({2_piece, 2}, &tmp1);
	p->mark_as_downloading({1_piece, 2}, &tmp1);

	std::vector<piece_block> picked;
	picked.clear();
	p->pick_pieces(string2vec("*******"), picked, 7 * blocks_per_piece, 0, nullptr
		, piece_picker::prioritize_partials, empty_vector, 20
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// don't pick both busy pieces, if there are already other blocks picked
	TEST_EQUAL(picked.size(), 7 * blocks_per_piece - 2);

	picked.clear();
	p->pick_pieces(string2vec("*******"), picked, 7 * blocks_per_piece, 0, nullptr
		, piece_picker::prioritize_partials
		| piece_picker::rarest_first, empty_vector, 20
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// don't pick both busy pieces, if there are already other blocks picked
	TEST_EQUAL(picked.size(), 7 * blocks_per_piece - 2);

	picked.clear();
	p->pick_pieces(string2vec("*******"), picked, 7 * blocks_per_piece, 0, nullptr
		, piece_picker::rarest_first, empty_vector, 20
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// don't pick both busy pieces, if there are already other blocks picked
	TEST_EQUAL(picked.size(), 7 * blocks_per_piece - 2);

	// make sure we still pick from a partial piece even when preferring whole pieces
	picked.clear();
	p->pick_pieces(string2vec(" *     "), picked, 1, blocks_per_piece, nullptr
		, piece_picker::rarest_first
			| piece_picker::align_expanded_pieces, empty_vector, 20
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// always only pick one busy piece
	TEST_EQUAL(picked.size(), 1);
	TEST_CHECK(picked.size() >= 1 && picked[0].piece_index == 1_piece);

	// don't pick locked pieces
	picked.clear();
	p->lock_piece(1_piece);
	p->pick_pieces(string2vec(" **    "), picked, 7, 0, nullptr
		, piece_picker::rarest_first, empty_vector, 20
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// always only pick one busy piece
	TEST_EQUAL(picked.size(), 3);
	TEST_CHECK(picked.size() >= 1 && picked[0].piece_index == 2_piece);

	p->restore_piece(1_piece);
	p->mark_as_downloading({2_piece, 0}, &tmp1);
	p->mark_as_downloading({2_piece, 1}, &tmp1);
	p->mark_as_downloading({2_piece, 3}, &tmp1);
	p->mark_as_downloading({1_piece, 0}, &tmp1);
	p->mark_as_downloading({1_piece, 1}, &tmp1);
	p->mark_as_downloading({1_piece, 2}, &tmp1);
	p->mark_as_downloading({1_piece, 3}, &tmp1);

	picked.clear();
	p->pick_pieces(string2vec(" **    "), picked, 2, 0, nullptr
		, piece_picker::rarest_first, empty_vector, 20
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// always only pick one busy piece
	TEST_EQUAL(picked.size(), 1);

	picked.clear();
	p->pick_pieces(string2vec(" **    "), picked, 2 * blocks_per_piece, 0, nullptr
		, piece_picker::prioritize_partials, empty_vector, 0
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// always only pick one busy piece
	TEST_EQUAL(picked.size(), 1);

	picked.clear();
	p->pick_pieces(string2vec(" **    "), picked, 2 * blocks_per_piece, 0, nullptr
		, piece_picker::prioritize_partials, empty_vector, 20
		, pc);
	TEST_CHECK(verify_pick(p, picked, true));
	print_pick(picked);
	// always only pick one busy piece
	TEST_EQUAL(picked.size(), 1);
}

TORRENT_TEST(dont_pick_locked_partial_pieces_prioritized)
{
	// make sure a locked partial piece never contributes a block when picked
	// through the prioritize_partials + rarest_first path, including when
	// there's enough free-block capacity to push pick_pieces() into the
	// heap-based ordering of partials (rather than a plain sort)
	auto p = setup_picker("11111111", "        ", "", "");

	// turn every piece into a partial (downloading) piece with 3 free
	// blocks each (out of 4), so num_free_blocks comfortably clears the
	// heap-capacity threshold even for a single requested block
	for (piece_index_t i(0); i < piece_index_t(8); ++i)
		p->mark_as_downloading(piece_block(i, 0), &tmp1);

	// lock one of the partial pieces; it must be skipped entirely, not just
	// yield zero blocks
	p->lock_piece(3_piece);

	std::vector<piece_block> picked;
	p->pick_pieces(string2vec("********"),
		picked,
		1,
		0,
		nullptr,
		piece_picker::rarest_first | piece_picker::prioritize_partials,
		empty_vector,
		20,
		pc);

	TEST_CHECK(verify_pick(p, picked, true));
	TEST_CHECK(!picked.empty());
	for (piece_block const& b : picked)
		TEST_CHECK(b.piece_index != 3_piece);
}

TORRENT_TEST(clear_peer)
{
	// test clear_peer
	auto p = setup_picker("1123333", "       ", "", "");
	p->mark_as_downloading({0_piece, 0}, &tmp1);
	p->mark_as_downloading({0_piece, 1}, &tmp2);
	p->mark_as_downloading({0_piece, 2}, &tmp3);
	p->mark_as_downloading({1_piece, 1}, &tmp1);
	p->mark_as_downloading({2_piece, 1}, &tmp2);
	p->mark_as_downloading({3_piece, 1}, &tmp3);

	std::vector<torrent_peer*> const expected_dls1{&tmp1, &tmp2, &tmp3, nullptr};
	std::vector<torrent_peer*> const expected_dls2{nullptr, &tmp1, nullptr, nullptr};
	std::vector<torrent_peer*> const expected_dls3{nullptr, &tmp2, nullptr, nullptr};
	std::vector<torrent_peer*> const expected_dls4{nullptr, &tmp3, nullptr, nullptr};
	std::vector<torrent_peer*> const expected_dls5{&tmp1, nullptr, &tmp3, nullptr};
	std::vector<torrent_peer*> dls = p->get_downloaders(0_piece);
	TEST_CHECK(dls == expected_dls1);
	dls = p->get_downloaders(1_piece);
	TEST_CHECK(dls == expected_dls2);
	dls = p->get_downloaders(2_piece);
	TEST_CHECK(dls == expected_dls3);
	dls = p->get_downloaders(3_piece);
	TEST_CHECK(dls == expected_dls4);

	p->clear_peer(&tmp2);
	dls = p->get_downloaders(0_piece);
	TEST_CHECK(dls == expected_dls5);
}

TORRENT_TEST(clear_all_peers)
{
	// test clear_all_peers
	auto p = setup_picker("1123333", "       ", "", "");
	p->mark_as_downloading({0_piece, 0}, &tmp1);
	p->mark_as_downloading({0_piece, 1}, &tmp2);
	p->mark_as_downloading({0_piece, 2}, &tmp3);
	p->mark_as_downloading({1_piece, 1}, &tmp1);
	p->mark_as_downloading({2_piece, 1}, &tmp2);
	p->mark_as_downloading({3_piece, 1}, &tmp3);

	std::vector<torrent_peer*> const all_null{nullptr, nullptr, nullptr, nullptr};

	p->clear_all_peers();
	TEST_CHECK(p->get_downloaders(0_piece) == all_null);
	TEST_CHECK(p->get_downloaders(1_piece) == all_null);
	TEST_CHECK(p->get_downloaders(2_piece) == all_null);
	TEST_CHECK(p->get_downloaders(3_piece) == all_null);
}

TORRENT_TEST(have_all_have_none)
{
	// test have_all and have_none
	auto p = setup_picker("0123333", "*      ", "", "");
	auto dc = p->distributed_copies();
	std::printf("distributed copies: %d.%03d\n", dc.first, dc.second);
	TEST_CHECK(dc == std::make_pair(1, 5000 / 7));
	p->inc_refcount_all(&tmp8);
	dc = p->distributed_copies();
	TEST_CHECK(dc == std::make_pair(2, 5000 / 7));
	p->dec_refcount_all(&tmp8);
	dc = p->distributed_copies();
	std::printf("distributed copies: %d.%03d\n", dc.first, dc.second);
	TEST_CHECK(dc == std::make_pair(1, 5000 / 7));
	p->inc_refcount(0_piece, &tmp0);
	p->dec_refcount_all(&tmp0);
	dc = p->distributed_copies();
	std::printf("distributed copies: %d.%03d\n", dc.first, dc.second);
	TEST_CHECK(dc == std::make_pair(0, 6000 / 7));
	TEST_CHECK(test_pick(p) == 2_piece);
}

TORRENT_TEST(have_all_have_none_seq_download)
{
	// test have_all and have_none
	auto p = setup_picker("0123333", "*      ", "", "");
	auto dc = p->distributed_copies();
	std::printf("distributed copies: %d.%03d\n", dc.first, dc.second);
	TEST_CHECK(dc == std::make_pair(1, 5000 / 7));
	p->inc_refcount_all(&tmp8);
	dc = p->distributed_copies();
	std::printf("distributed copies: %d.%03d\n", dc.first, dc.second);
	TEST_CHECK(dc == std::make_pair(2, 5000 / 7));
	TEST_CHECK(test_pick(p) == 1_piece);
}

TORRENT_TEST(inc_ref_dec_ref)
{
	// test inc_ref and dec_ref
	auto p = setup_picker("1233333", "     * ", "", "");
	TEST_CHECK(test_pick(p) == 0_piece);

	p->dec_refcount(0_piece, &tmp0);
	TEST_CHECK(test_pick(p) == 1_piece);

	p->dec_refcount(4_piece, &tmp0);
	p->dec_refcount(4_piece, &tmp1);
	TEST_CHECK(test_pick(p) == 4_piece);

	// decrease refcount on something that's not in the piece list
	p->dec_refcount(5_piece, &tmp0);
	p->inc_refcount(5_piece, &tmp0);

	typed_bitfield<piece_index_t> bits = string2vec("*      ");
	TEST_EQUAL(bits.get_bit(0_piece), true);
	TEST_EQUAL(bits.get_bit(1_piece), false);
	TEST_EQUAL(bits.get_bit(2_piece), false);
	TEST_EQUAL(bits.get_bit(3_piece), false);
	TEST_EQUAL(bits.get_bit(4_piece), false);
	TEST_EQUAL(bits.get_bit(5_piece), false);
	TEST_EQUAL(bits.get_bit(6_piece), false);
	p->inc_refcount(bits, &tmp0);
	bits = string2vec("    *  ");

	TEST_EQUAL(bits.get_bit(0_piece), false);
	TEST_EQUAL(bits.get_bit(1_piece), false);
	TEST_EQUAL(bits.get_bit(2_piece), false);
	TEST_EQUAL(bits.get_bit(3_piece), false);
	TEST_EQUAL(bits.get_bit(4_piece), true);
	TEST_EQUAL(bits.get_bit(5_piece), false);
	TEST_EQUAL(bits.get_bit(6_piece), false);
	p->dec_refcount(bits, &tmp2);
	TEST_EQUAL(test_pick(p), 0_piece);
}

TORRENT_TEST(prefer_cnotiguous_blocks)
{
	// test prefer_contiguous_blocks
	auto p = setup_picker("1111111", "       ", "", "");
	auto picked = pick_pieces(p, "*******", 1, 3 * blocks_per_piece
		, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) >= 3 * blocks_per_piece);
	piece_block b = picked.front();
	for (std::size_t i = 1; i < picked.size(); ++i)
	{
		TEST_CHECK(static_cast<int>(picked[i].piece_index) * blocks_per_piece + picked[i].block_index
			== static_cast<int>(b.piece_index) * blocks_per_piece + b.block_index + 1);
		b = picked[i];
	}

	picked = pick_pieces(p, "*******", 1, 3 * blocks_per_piece
		, nullptr, options, empty_vector);
	TEST_CHECK(int(picked.size()) >= 3 * blocks_per_piece);
	b = picked.front();
	for (std::size_t i = 1; i < picked.size(); ++i)
	{
		TEST_CHECK(static_cast<int>(picked[i].piece_index) * blocks_per_piece + picked[i].block_index
			== static_cast<int>(b.piece_index) * blocks_per_piece + b.block_index + 1);
		b = picked[i];
	}

	// make sure pieces that don't match the 'whole pieces' requirement
	// are picked if there's no other choice
	p = setup_picker("1111111", "       ", "", "");
	p->mark_as_downloading({2_piece, 2}, &tmp1);
	picked = pick_pieces(p, "*******", 7 * blocks_per_piece - 1, blocks_per_piece
		, nullptr, options, empty_vector);
	TEST_CHECK(picked.size() == 7 * blocks_per_piece - 1);
	TEST_CHECK(std::find(picked.begin(), picked.end(), piece_block(2_piece, 2)) == picked.end());
}

namespace {

enum class partial_state
{
	// a stopped peer has supplied just the first block
	first_block_finished,
	// competing peers leave isolated free blocks in the partials
	fragmented,
};

// expect_contiguous false means the picker is expected to fall back to
// completing the partial pieces
void test_partial_limit(int const piece_blocks,
	int const num_partials,
	int const num_peers,
	partial_state const state,
	picker_options_t const extra_options,
	bool const expect_contiguous)
{
	bool const fragmented = state == partial_state::fragmented;
	for (auto const order : {piece_picker::sequential, piece_picker::rarest_first})
	{
		auto p = setup_picker("1111", "    ", "", "", piece_blocks * default_block_size);
		// make the partial pieces the rarest, so rarest-first reaches them before
		// the fresh ones
		for (piece_index_t i{num_partials}; i < 4_piece; ++i)
			p->inc_refcount(i, &tmp2);
		for (piece_index_t i{0}; i < piece_index_t{num_partials}; ++i)
		{
			if (fragmented)
			{
				for (int b = 1; b < piece_blocks; b += 2)
					p->mark_as_downloading({i, b}, &tmp1);
			}
			else
			{
				p->mark_as_finished({i, 0}, &tmp1);
			}
		}

		std::vector<piece_block> picked;
		p->pick_pieces(string2vec("****"),
			picked,
			2,
			piece_blocks,
			nullptr,
			order | extra_options,
			empty_vector,
			num_peers,
			pc);
		TEST_CHECK(verify_pick(p, picked));

		TEST_EQUAL(int(picked.size()), expect_contiguous ? piece_blocks - (fragmented ? 0 : 1) : 2);
		if (picked.empty())
			return;
		if (expect_contiguous && fragmented)
			TEST_CHECK(picked.front().piece_index >= piece_index_t{num_partials});
		else
			TEST_CHECK(picked.front().piece_index < piece_index_t{num_partials});
		for (std::size_t b = 1; b < picked.size(); ++b)
		{
			TEST_EQUAL(picked[b].piece_index, picked.front().piece_index);
			TEST_EQUAL(picked[b].block_index,
				picked[b - 1].block_index + (fragmented && !expect_contiguous ? 2 : 1));
		}
	}
}

// ignore_partial_limit must not prevent picking the free blocks of
// fragmented partial pieces
void test_partial_limit_fallback(picker_options_t const extra_options, bool const allow_fresh_piece)
{
	auto p = setup_picker("1111", "    ", "", "", 1024 * default_block_size);
	for (piece_index_t i{0}; i < 3_piece; ++i)
		for (int b = 1; b < 1024; b += 2)
			p->mark_as_downloading({i, b}, &tmp1);
	if (!allow_fresh_piece)
		p->set_piece_priority(3_piece, dont_download);

	std::vector<piece_block> picked;
	p->pick_pieces(string2vec("****"),
		picked,
		2,
		1024,
		nullptr,
		piece_picker::sequential | piece_picker::ignore_partial_limit | extra_options,
		empty_vector,
		20,
		pc);
	TEST_CHECK(verify_pick(p, picked));
	TEST_EQUAL(picked.size(), 2);
	for (auto const& b : picked)
	{
		TEST_CHECK(b.piece_index < 3_piece);
		TEST_EQUAL(b.block_index % 2, 0);
	}
}

} // anonymous namespace

// 2 partial 16 MiB pieces are below the 32 MiB partial byte limit
TORRENT_TEST(partial_limit_below_byte_limit)
{
	test_partial_limit(1024, 2, 20, partial_state::first_block_finished, {}, true);
}

TORRENT_TEST(partial_limit_below_byte_limit_fragmented)
{
	test_partial_limit(1024, 2, 20, partial_state::fragmented, {}, true);
}

// 3 partial 16 MiB pieces exceed the 32 MiB partial byte limit
TORRENT_TEST(partial_limit_byte_limit)
{
	test_partial_limit(1024, 3, 20, partial_state::first_block_finished, {}, false);
}

TORRENT_TEST(partial_limit_byte_limit_fragmented)
{
	test_partial_limit(1024, 3, 20, partial_state::fragmented, {}, false);
}

TORRENT_TEST(partial_limit_byte_limit_ignored)
{
	test_partial_limit(
		1024, 3, 20, partial_state::first_block_finished, piece_picker::ignore_partial_limit, true);
}

TORRENT_TEST(partial_limit_byte_limit_ignored_fragmented)
{
	test_partial_limit(
		1024, 3, 20, partial_state::fragmented, piece_picker::ignore_partial_limit, true);
}

// 2 partial pieces exceed the limit of 1.5 partials per peer
TORRENT_TEST(partial_limit_peer_limit)
{
	test_partial_limit(4, 2, 1, partial_state::first_block_finished, {}, false);
}

TORRENT_TEST(partial_limit_peer_limit_fragmented)
{
	test_partial_limit(4, 2, 1, partial_state::fragmented, {}, false);
}

TORRENT_TEST(partial_limit_peer_limit_ignored)
{
	test_partial_limit(
		4, 2, 1, partial_state::first_block_finished, piece_picker::ignore_partial_limit, true);
}

TORRENT_TEST(partial_limit_peer_limit_ignored_fragmented)
{
	test_partial_limit(
		4, 2, 1, partial_state::fragmented, piece_picker::ignore_partial_limit, true);
}

// the only pickable pieces are fragmented partials
TORRENT_TEST(ignore_partial_limit_fallback) { test_partial_limit_fallback({}, false); }

// prioritize_partials still takes precedence over a fresh piece
TORRENT_TEST(ignore_partial_limit_prioritize_partials)
{
	test_partial_limit_fallback(piece_picker::prioritize_partials, true);
}

TORRENT_TEST(prefer_aligned_whole_pieces)
{
	auto p = setup_picker("2222221222222222", "                ", "", "");
	auto picked = pick_pieces(p, "****************", 1, 4 * blocks_per_piece, nullptr
		, options | piece_picker::align_expanded_pieces, empty_vector);

	// the piece picker should pick piece 5, and then align it to even 4 pieces
	// i.e. it should have picked pieces: 4,5,6,7
	print_pick(picked);
	TEST_EQUAL(picked.size(), 4 * blocks_per_piece);

	std::set<piece_index_t> picked_pieces;
	for (auto idx : picked) picked_pieces.insert(idx.piece_index);

	TEST_CHECK(picked_pieces.size() == 4);
	std::set<piece_index_t> const expected_pieces{4_piece,5_piece,6_piece,7_piece};
	TEST_CHECK(picked_pieces == expected_pieces);
}

TORRENT_TEST(expand_piece)
{
	// 11 pieces. making one piece the rarest forces the picker to pick
	// that one first, which is where prefer_contiguous_blocks causes it
	// to expand into neighboring pieces.
	auto const rarest_at = [](int const pos) {
		std::string avail(11, '2');
		avail[std::size_t(pos)] = '1';
		return avail;
	};
	std::string const have_none(11, ' ');
	std::string const bitfield(11, '*');

	// odd span: the extra pieces beyond the rarest one split evenly
	// between backward and forward
	{
		auto p = setup_picker(rarest_at(5).c_str(), have_none.c_str(), "", "");
		auto picked = pick_pieces(p,
			bitfield.c_str(),
			3 * blocks_per_piece,
			3 * blocks_per_piece,
			nullptr,
			piece_picker::rarest_first);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{4_piece, 5_piece, 6_piece}));
	}

	// even span: the extra pieces split evenly except for one, which
	// goes backward because backward is tried first each round
	{
		auto p = setup_picker(rarest_at(5).c_str(), have_none.c_str(), "", "");
		auto picked = pick_pieces(p,
			bitfield.c_str(),
			4 * blocks_per_piece,
			4 * blocks_per_piece,
			nullptr,
			piece_picker::rarest_first);
		TEST_CHECK(
			piece_set(picked) == (std::set<piece_index_t>{3_piece, 4_piece, 5_piece, 6_piece}));
	}

	// backwards blocked immediately (piece 4 already flushed): the
	// entire budget falls forward
	{
		std::string have = have_none;
		have[4] = 'X';
		auto p = setup_picker(rarest_at(5).c_str(), have.c_str(), "", "");
		auto picked = pick_pieces(p,
			bitfield.c_str(),
			3 * blocks_per_piece,
			3 * blocks_per_piece,
			nullptr,
			piece_picker::rarest_first);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{5_piece, 6_piece, 7_piece}));
	}

	// forwards blocked immediately (piece 6 already flushed): the
	// entire budget falls backward
	{
		std::string have = have_none;
		have[6] = 'X';
		auto p = setup_picker(rarest_at(5).c_str(), have.c_str(), "", "");
		auto picked = pick_pieces(p,
			bitfield.c_str(),
			3 * blocks_per_piece,
			3 * blocks_per_piece,
			nullptr,
			piece_picker::rarest_first);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{3_piece, 4_piece, 5_piece}));
	}

	// both sides blocked (pieces 4 and 6 flushed): piece 5 is picked alone,
	// so only ask for exactly that much, to avoid the picker moving on to
	// (unpredictably) pick additional, unrelated pieces to fill the request
	{
		std::string have = have_none;
		have[4] = 'X';
		have[6] = 'X';
		auto p = setup_picker(rarest_at(5).c_str(), have.c_str(), "", "");
		auto picked = pick_pieces(p,
			bitfield.c_str(),
			1 * blocks_per_piece,
			3 * blocks_per_piece,
			nullptr,
			piece_picker::rarest_first);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{5_piece}));
	}

	// clamped at the start of the torrent: the unused backward budget
	// falls forward
	{
		auto p = setup_picker(rarest_at(0).c_str(), have_none.c_str(), "", "");
		auto picked = pick_pieces(p,
			bitfield.c_str(),
			3 * blocks_per_piece,
			3 * blocks_per_piece,
			nullptr,
			piece_picker::rarest_first);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{0_piece, 1_piece, 2_piece}));
	}

	// clamped at the end of the torrent: the unused forward budget
	// falls backward
	{
		auto p = setup_picker(rarest_at(10).c_str(), have_none.c_str(), "", "");
		auto picked = pick_pieces(p,
			bitfield.c_str(),
			3 * blocks_per_piece,
			3 * blocks_per_piece,
			nullptr,
			piece_picker::rarest_first);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{8_piece, 9_piece, 10_piece}));
	}
}

TORRENT_TEST(expand_piece_align_expanded_pieces)
{
	// 12 pieces. making one piece the rarest forces the picker to pick
	// that one first, which is where align_expanded_pieces determines
	// which grid cell gets expanded to.
	auto const rarest_at = [](int const pos) {
		std::string avail(12, '2');
		avail[std::size_t(pos)] = '1';
		return avail;
	};
	std::string const have_none(12, ' ');
	std::string const bitfield(12, '*');
	auto const align = piece_picker::rarest_first | piece_picker::align_expanded_pieces;

	// a single piece worth of contiguous blocks means every piece is its
	// own alignment cell, regardless of which piece is requested
	for (int const pos : {0, 5, 11})
	{
		auto p = setup_picker(rarest_at(pos).c_str(), have_none.c_str(), "", "");
		auto picked = pick_pieces(
			p, bitfield.c_str(), 1 * blocks_per_piece, 1 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{piece_index_t(pos)}));
	}

	// 2-piece alignment cells: (0,1) (2,3) (4,5) ... (10,11). both pieces
	// in a cell expand to the same range
	{
		auto p4 = setup_picker(rarest_at(4).c_str(), have_none.c_str(), "", "");
		auto picked4 = pick_pieces(
			p4, bitfield.c_str(), 2 * blocks_per_piece, 2 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked4) == (std::set<piece_index_t>{4_piece, 5_piece}));

		auto p5 = setup_picker(rarest_at(5).c_str(), have_none.c_str(), "", "");
		auto picked5 = pick_pieces(
			p5, bitfield.c_str(), 2 * blocks_per_piece, 2 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked5) == (std::set<piece_index_t>{4_piece, 5_piece}));

		// aligned to the start and end of the torrent too
		auto p0 = setup_picker(rarest_at(0).c_str(), have_none.c_str(), "", "");
		auto picked0 = pick_pieces(
			p0, bitfield.c_str(), 2 * blocks_per_piece, 2 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked0) == (std::set<piece_index_t>{0_piece, 1_piece}));

		auto p11 = setup_picker(rarest_at(11).c_str(), have_none.c_str(), "", "");
		auto picked11 = pick_pieces(
			p11, bitfield.c_str(), 2 * blocks_per_piece, 2 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked11) == (std::set<piece_index_t>{10_piece, 11_piece}));
	}

	// the alignment grid depends on contiguous_blocks: the same piece (4)
	// falls in a different cell when the requested contiguous size changes
	{
		auto p_2 = setup_picker(rarest_at(4).c_str(), have_none.c_str(), "", "");
		auto picked_2 = pick_pieces(
			p_2, bitfield.c_str(), 2 * blocks_per_piece, 2 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked_2) == (std::set<piece_index_t>{4_piece, 5_piece}));

		auto p_3 = setup_picker(rarest_at(4).c_str(), have_none.c_str(), "", "");
		auto picked_3 = pick_pieces(
			p_3, bitfield.c_str(), 3 * blocks_per_piece, 3 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked_3) == (std::set<piece_index_t>{3_piece, 4_piece, 5_piece}));

		TEST_CHECK(piece_set(picked_2) != piece_set(picked_3));

		// piece 6 falls at the start of its own 3-piece cell
		auto p6_3 = setup_picker(rarest_at(6).c_str(), have_none.c_str(), "", "");
		auto picked6_3 = pick_pieces(
			p6_3, bitfield.c_str(), 3 * blocks_per_piece, 3 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked6_3) == (std::set<piece_index_t>{6_piece, 7_piece, 8_piece}));
	}

	// an obstruction inside the alignment cell (piece 3 already flushed)
	// stops the backward expansion at the obstruction, it does not spill
	// over into a different cell. only ask for exactly that much, to avoid
	// the picker moving on to pick additional, unrelated pieces
	{
		std::string have = have_none;
		have[3] = 'X';
		auto p = setup_picker(rarest_at(5).c_str(), have.c_str(), "", "");
		auto picked = pick_pieces(
			p, bitfield.c_str(), 2 * blocks_per_piece, 3 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{4_piece, 5_piece}));
	}

	// the alignment cell for the last piece of a torrent can extend past
	// the end of the torrent; the range must be clamped, not read out of
	// bounds. only ask for exactly that much, same reasoning as above
	{
		std::string const avail10(10, '2');
		std::string avail10_rarest = avail10;
		avail10_rarest[9] = '1';
		std::string const have10(10, ' ');
		std::string const bitfield10(10, '*');
		auto p = setup_picker(avail10_rarest.c_str(), have10.c_str(), "", "");
		auto picked = pick_pieces(
			p, bitfield10.c_str(), 1 * blocks_per_piece, 3 * blocks_per_piece, nullptr, align);
		TEST_CHECK(piece_set(picked) == (std::set<piece_index_t>{9_piece}));
	}
}

TORRENT_TEST(parole_mode)
{
	// test parole mode
	auto p = setup_picker("3333133", "       ", "", "");
	p->mark_as_finished({0_piece, 0}, nullptr);
	auto picked = pick_pieces(p, "*******", 1, blocks_per_piece, nullptr

		, options | piece_picker::on_parole | piece_picker::prioritize_partials, empty_vector);
	TEST_EQUAL(int(picked.size()), blocks_per_piece - 1);
	for (int i = 1; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(0_piece, i + 1));

	// make sure that the partial piece is not picked by a
	// peer that is has not downloaded/requested the other blocks
	picked = pick_pieces(p, "*******", 1, blocks_per_piece
		, &peer_struct
		, options | piece_picker::on_parole | piece_picker::prioritize_partials, empty_vector);
	TEST_EQUAL(int(picked.size()), blocks_per_piece);
	for (int i = 1; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(4_piece, i));
}

TORRENT_TEST(parole_mode_pad_blocks)
{
	// pad blocks are not downloaded from anyone. They must not prevent a peer
	// on parole from picking the rest of a piece it's the only downloader of
	auto const p = setup_picker("1111111", "       ", "", "");
	p->set_pad_bytes(2_piece, default_block_size);
	p->mark_as_downloading({2_piece, 0}, &peer_struct);

	auto picked = pick_pieces(p,
		"  *    ",
		1,
		0,
		&peer_struct,
		options | piece_picker::on_parole | piece_picker::prioritize_partials,
		empty_vector);
	TEST_CHECK(picked == std::vector<piece_block>{piece_block(2_piece, 1)});

	// another peer on parole is still not allowed to join the piece
	picked = pick_pieces(p,
		"  *    ",
		1,
		0,
		tmp_peer,
		options | piece_picker::on_parole | piece_picker::prioritize_partials,
		empty_vector);
	TEST_EQUAL(int(picked.size()), 0);
}

namespace {

std::shared_ptr<piece_picker> setup_padded_picker()
{
	auto p = setup_picker("1111111", "       ", "", "");
	p->set_pad_bytes(2_piece, default_block_size);
	return p;
}

}

TORRENT_TEST(abort_download_pad_blocks)
{
	auto const p = setup_padded_picker();
	p->mark_as_downloading({2_piece, 0}, tmp_peer);
	p->abort_download({2_piece, 0}, tmp_peer);
	TEST_CHECK(p->get_download_queue().empty());

	// a peer on parole is handed the whole piece, since it's no longer partial
	auto const picked = pick_pieces(p,
		"  *    ",
		blocks_per_piece,
		0,
		&peer_struct,
		options | piece_picker::on_parole | piece_picker::prioritize_partials,
		empty_vector);
	TEST_CHECK((picked
		== std::vector<piece_block>{
			piece_block(2_piece, 0), piece_block(2_piece, 1), piece_block(2_piece, 2)}));
}

TORRENT_TEST(write_failed_pad_blocks)
{
	auto const p = setup_padded_picker();
	p->mark_as_downloading({2_piece, 0}, tmp_peer);
	p->mark_as_writing({2_piece, 0}, tmp_peer);
	p->write_failed({2_piece, 0});

	// the piece stays locked until restore_piece(), even though no payload
	// block is in flight
	TEST_EQUAL(int(p->get_download_queue().size()), 1);
	auto picked = pick_pieces(p, "  *    ", blocks_per_piece, 0, nullptr);
	TEST_EQUAL(int(picked.size()), 0);

	p->restore_piece(2_piece);
	TEST_CHECK(p->get_download_queue().empty());
	picked = pick_pieces(p, "  *    ", blocks_per_piece, 0, nullptr);
	TEST_CHECK((picked
		== std::vector<piece_block>{
			piece_block(2_piece, 0), piece_block(2_piece, 1), piece_block(2_piece, 2)}));
}

TORRENT_TEST(write_failed_pad_blocks_hashing_priority)
{
	auto const p = setup_padded_picker();
	p->mark_as_downloading({2_piece, 0}, tmp_peer);
	p->mark_as_writing({2_piece, 0}, tmp_peer);
	p->started_hash_job(2_piece);
	p->set_piece_priority(2_piece, dont_download);
	p->write_failed({2_piece, 0});
	p->completed_hash_job(2_piece);

	// the piece must move out of the zero-priority bucket, or the invariant
	// check fails
	p->set_piece_priority(2_piece, default_priority);
	auto const picked = pick_pieces(p, "  *    ", blocks_per_piece, 0, nullptr);
	TEST_EQUAL(int(picked.size()), 0);

	p->restore_piece(2_piece);
	TEST_CHECK(p->get_download_queue().empty());
}

TORRENT_TEST(mark_as_canceled_pad_blocks_hashing_priority)
{
	auto const p = setup_padded_picker();
	p->mark_as_downloading({2_piece, 0}, tmp_peer);
	p->mark_as_writing({2_piece, 0}, tmp_peer);
	p->started_hash_job(2_piece);
	p->set_piece_priority(2_piece, dont_download);
	p->mark_as_canceled({2_piece, 0}, nullptr);
	TEST_EQUAL(int(p->get_download_queue().size()), 1);

	p->completed_hash_job(2_piece);
	TEST_CHECK(p->get_download_queue().empty());

	p->set_piece_priority(2_piece, default_priority);
	auto const picked = pick_pieces(p, "  *    ", blocks_per_piece, 0, nullptr);
	TEST_CHECK((picked
		== std::vector<piece_block>{
			piece_block(2_piece, 0), piece_block(2_piece, 1), piece_block(2_piece, 2)}));
}

TORRENT_TEST(mark_as_canceled_hashing)
{
	auto const p = setup_picker("1111111", "       ", "", "");
	p->mark_as_downloading({1_piece, 0}, tmp_peer);
	p->mark_as_writing({1_piece, 0}, tmp_peer);
	p->started_hash_job(1_piece);
	p->mark_as_canceled({1_piece, 0}, nullptr);
	TEST_EQUAL(p->piece_stats(1_piece).downloading, 1);

	p->completed_hash_job(1_piece);
	TEST_EQUAL(p->piece_stats(1_piece).downloading, 0);
}

TORRENT_TEST(mark_as_canceled_pad_blocks)
{
	auto const p = setup_padded_picker();
	p->mark_as_downloading({2_piece, 0}, tmp_peer);
	p->mark_as_writing({2_piece, 0}, tmp_peer);
	p->mark_as_canceled({2_piece, 0}, nullptr);
	TEST_CHECK(p->get_download_queue().empty());
}

TORRENT_TEST(restore_piece_blocks_pad_blocks)
{
	auto const p = setup_padded_picker();
	p->mark_as_finished({2_piece, 0}, nullptr);
	p->mark_as_finished({2_piece, 1}, nullptr);
	p->mark_as_finished({2_piece, 2}, nullptr);
	TEST_EQUAL(int(p->get_download_queue().size()), 1);

	p->restore_piece(2_piece, std::vector<int>{0, 1, 2});
	TEST_CHECK(p->get_download_queue().empty());
}

TORRENT_TEST(mark_as_finished_pad_block)
{
	auto const p = setup_padded_picker();
	p->mark_as_finished({2_piece, 3}, nullptr);
	TEST_CHECK(p->get_download_queue().empty());
}

TORRENT_TEST(suggested_pieces)
{
	// test suggested pieces
	auto p = setup_picker("1111222233334444", "                ", "", "");
	int v[] = {1, 5};
	const std::vector<piece_index_t> suggested_pieces(v, v + 2);

	auto picked = pick_pieces(p, "****************", 1, blocks_per_piece
		, nullptr, options, suggested_pieces);
	TEST_CHECK(int(picked.size()) >= blocks_per_piece);
	for (int i = 1; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(1_piece, i));
	p->set_piece_priority(0_piece, dont_download);
	p->set_piece_priority(1_piece, dont_download);
	p->set_piece_priority(2_piece, dont_download);
	p->set_piece_priority(3_piece, dont_download);

	picked = pick_pieces(p, "****************", 1, blocks_per_piece
		, nullptr, options, suggested_pieces);
	TEST_CHECK(int(picked.size()) >= blocks_per_piece);
	for (int i = 1; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(5_piece, i));

	p = setup_picker("1111222233334444", "****            ", "", "");
	picked = pick_pieces(p, "****************", 1, blocks_per_piece
		, nullptr, options, suggested_pieces);
	TEST_CHECK(int(picked.size()) >= blocks_per_piece);
	for (int i = 1; i < int(picked.size()); ++i)
		TEST_CHECK(picked[std::size_t(i)] == piece_block(5_piece, i));
}

TORRENT_TEST(bitfield_optimization)
{
	// test bitfield optimization
	// we have less than half of the pieces
	auto p = setup_picker("2122222211221222", "                ", "", "");
	// make sure it's not dirty
	pick_pieces(p, "****************", 1, blocks_per_piece, nullptr);
	print_availability(p);
	p->dec_refcount(string2vec("**  **  **  *   "), &tmp0);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "1022112200220222"));
	// make sure it's not dirty
	pick_pieces(p, "****************", 1, blocks_per_piece, nullptr);
	p->inc_refcount(string2vec(" **  **  *   *  "), &tmp8);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "1132123201220322"));
}

TORRENT_TEST(sparse_bitfield_boundaries)
{
	constexpr int num_pieces = 65;
	auto p = std::make_shared<piece_picker>(
		std::int64_t(num_pieces) * default_piece_size, default_piece_size);

	typed_bitfield<piece_index_t> pieces(num_pieces, false);
	for (piece_index_t const piece :
		{0_piece, 7_piece, 8_piece, 31_piece, 32_piece, 63_piece, 64_piece})
		pieces.set_bit(piece);

	// Build the piece list so the sparse incremental-update path is used.
	std::string const peer_pieces(num_pieces, '*');
	pick_pieces(p, peer_pieces.c_str(), 1, blocks_per_piece, nullptr);

	p->inc_refcount(pieces, &tmp0);
	aux::vector<int, piece_index_t> availability;
	p->get_availability(availability);
	for (auto const piece : pieces.range())
		TEST_EQUAL(availability[piece], pieces[piece] ? 1 : 0);

	p->dec_refcount(pieces, &tmp0);
	p->get_availability(availability);
	for (int const peers : availability)
		TEST_EQUAL(peers, 0);
}

TORRENT_TEST(bitfield_padding)
{
	constexpr int num_pieces = 72;
	auto p = std::make_shared<piece_picker>(
		std::int64_t(num_pieces) * default_piece_size, default_piece_size);

	// The mutable byte buffer may contain set padding bits. They are outside
	// the bitfield's logical size and must not affect piece availability.
	typed_bitfield<piece_index_t> pieces(65, false);
	pieces.set_bit(64_piece);
	pieces.data()[8] = static_cast<char>(0xc0);

	p->inc_refcount(pieces, &tmp0);
	aux::vector<int, piece_index_t> availability;
	p->get_availability(availability);
	TEST_EQUAL(availability[64_piece], 1);
	TEST_EQUAL(availability[65_piece], 0);

	p->dec_refcount(pieces, &tmp0);
	p->get_availability(availability);
	for (int const peers : availability)
		TEST_EQUAL(peers, 0);
}

TORRENT_TEST(bitfield_update_threshold)
{
	constexpr int num_pieces = 100;
	auto p = std::make_shared<piece_picker>(
		std::int64_t(num_pieces) * default_piece_size, default_piece_size);

	// Build the piece list so bulk updates can choose between updating it in
	// place and marking it dirty.
	std::string const peer_pieces(num_pieces, '*');
	pick_pieces(p, peer_pieces.c_str(), 1, blocks_per_piece, nullptr);

	typed_bitfield<piece_index_t> below_threshold(num_pieces, false);
	for (int i = 0; i < 49; ++i)
		below_threshold.set_bit(piece_index_t(i));
	p->inc_refcount(below_threshold, &tmp0);
	p->dec_refcount(below_threshold, &tmp0);

	typed_bitfield<piece_index_t> at_threshold = below_threshold;
	at_threshold.set_bit(49_piece);
	p->inc_refcount(at_threshold, &tmp0);

	typed_bitfield<piece_index_t> while_dirty(num_pieces, false);
	while_dirty.set_bit(99_piece);
	p->inc_refcount(while_dirty, &tmp1);

	aux::vector<int, piece_index_t> availability;
	p->get_availability(availability);
	for (piece_index_t const piece : availability.range())
		TEST_EQUAL(availability[piece], static_cast<int>(piece) < 50 || piece == 99_piece ? 1 : 0);

	p->dec_refcount(while_dirty, &tmp1);
	p->dec_refcount(at_threshold, &tmp0);
	p->get_availability(availability);
	for (int const peers : availability)
		TEST_EQUAL(peers, 0);
}

TORRENT_TEST(seed_optimization)
{
	// test seed optimization
	auto p = setup_picker("0000000000000000", "                ", "", "");

	// make sure it's not dirty
	pick_pieces(p, "****************", 1, blocks_per_piece, nullptr);

	p->inc_refcount_all(&tmp0);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "1111111111111111"));

	pick_pieces(p, "****************", 1, blocks_per_piece, nullptr);
	p->dec_refcount(string2vec("  ****  **      "), &tmp0);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "1100001100111111"));

	pick_pieces(p, "****************", 1, blocks_per_piece, nullptr);
	p->inc_refcount(string2vec("  ****  **      "), &tmp0);
	TEST_CHECK(verify_availability(p, "1111111111111111"));

	pick_pieces(p, "****************", 1, blocks_per_piece, nullptr);
	p->dec_refcount_all(&tmp0);
	TEST_CHECK(verify_availability(p, "0000000000000000"));

	p->inc_refcount_all(&tmp1);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "1111111111111111"));

	pick_pieces(p, "****************", 1, blocks_per_piece, nullptr);
	p->dec_refcount(3_piece, &tmp1);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "1110111111111111"));

	p->inc_refcount(string2vec("****************"), &tmp2);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "2221222222222222"));

	p->inc_refcount(string2vec("* * * * * * * * "), &tmp3);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "3231323232323232"));

	p->dec_refcount(string2vec("****************"), &tmp2);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "2120212121212121"));

	p->dec_refcount(string2vec("* * * * * * * * "), &tmp3);
	print_availability(p);
	TEST_CHECK(verify_availability(p, "1110111111111111"));
}

TORRENT_TEST(reversed_peers)
{
	// test reversed peers
	auto p = setup_picker("3333333", "  *****", "", "");

	// a reversed peer picked a block from piece 0
	// This should make the piece reversed
	p->mark_as_downloading({0_piece, 0}, &tmp1
		, piece_picker::reverse);

	TEST_EQUAL(test_pick(p, piece_picker::rarest_first), 1_piece);

	// make sure another reversed peer pick the same piece
	TEST_EQUAL(test_pick(p, piece_picker::rarest_first | piece_picker::reverse), 0_piece);
}

TORRENT_TEST(reversed_piece_upgrade)
{
	// test reversed pieces upgrading to normal pieces
	auto p = setup_picker("3333333", "  *****", "", "");

	// make piece 0 partial and reversed
	p->mark_as_downloading({0_piece, 1}, &tmp1
		, piece_picker::reverse);
	TEST_EQUAL(test_pick(p), 1_piece);

	// now have a regular peer pick the reversed block. It should now
	// have turned into a regular one and be prioritized
	p->mark_as_downloading({0_piece, 2}, &tmp1);
	TEST_EQUAL(test_pick(p), 0_piece);
}

TORRENT_TEST(reversed_piece_downgrade)
{
// test pieces downgrading to reversed pieces
// now make sure a piece can be demoted to reversed if there are no
// other outstanding requests

	auto p = setup_picker("3333333", "       ", "", "");

	// make piece 0 partial and not reversed
	p->mark_as_finished({0_piece, 1}, &tmp1);

	// a reversed peer picked a block from piece 0
	// This should make the piece reversed
	p->mark_as_downloading({0_piece, 0}, &tmp1
		, piece_picker::reverse);

	TEST_EQUAL(test_pick(p, piece_picker::rarest_first | piece_picker::reverse), 0_piece);
}

TORRENT_TEST(piece_stats)
{
	auto p = setup_picker("3456789", "*      ", "", "0300000");

	piece_picker::piece_stats_t stat = p->piece_stats(0_piece);
	TEST_EQUAL(stat.peer_count, 3);
	TEST_EQUAL(stat.flushed, 1);
	TEST_EQUAL(stat.downloading, 0);

	stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.peer_count, 4);
	TEST_EQUAL(stat.flushed, 0);
	TEST_EQUAL(stat.downloading, 1);
}

TORRENT_TEST(piece_passed)
{
	auto p = setup_picker("1111111", "*      ", "", "0300000");

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->have().num_pieces, 1);

	p->piece_passed(1_piece);
	TEST_EQUAL(p->num_have(), 2);
	TEST_EQUAL(p->have().num_pieces, 2);

	p->piece_flushed(1_piece);
	TEST_EQUAL(p->have().num_pieces, 2);

	p->mark_as_finished({2_piece, 0}, &tmp1);
	p->piece_passed(2_piece);
	TEST_EQUAL(p->num_have(), 3);
	// since the hash check passed we "have" the piece.
	TEST_EQUAL(p->have().num_pieces, 3);
	TEST_EQUAL(p->is_piece_flushed(0_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(2_piece), false);

	// piece 2 already passed the hash check, as soon as we've
	// written all the blocks to disk, we should have that piece too
	p->mark_as_finished({2_piece, 1}, &tmp1);
	p->mark_as_finished({2_piece, 2}, &tmp1);
	p->mark_as_finished({2_piece, 3}, &tmp1);
	TEST_EQUAL(p->is_piece_flushed(2_piece), true);
}

// The picker may be notified of piece_passed() while some blocks are still in
// state_writing, leaving the piece in a transient state: passed_hash_check is
// set, the piece is in m_downloads, but p.flushed() is still false.
// set_piece_priority() must account for this case so that filtering or
// un-filtering such a piece keeps m_num_filtered / m_num_have_filtered
// consistent with what check_invariant() computes by walking m_piece_map.
TORRENT_TEST(set_piece_priority_passed_hash_check)
{
	// piece 1 has blocks 0,1,2 finished but block 3 still pending
	auto p = setup_picker("1111111", "       ", "", "0700000");

	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);
	TEST_EQUAL(p->num_have(), 0);
	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->have_want().num_pieces, 0);

	// hash check arrives ahead of the last write completion
	p->piece_passed(1_piece);

	TEST_EQUAL(p->have_piece(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->have_want().num_pieces, 1);

	// filter the piece while it is in the transient state. without the fix,
	// this would drive m_num_filtered out of sync with the invariant scan
	// (which classifies the piece as filtered + had).
	p->set_piece_priority(1_piece, dont_download);

	TEST_EQUAL(p->have_piece(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->want().num_pieces, 6);
	TEST_EQUAL(p->have_want().num_pieces, 0);

	// the late mark_as_finished must drive piece_flushed() since
	// passed_hash_check is set, and counters must stay consistent.
	p->mark_as_finished({1_piece, 3}, &tmp1);

	TEST_EQUAL(p->have_piece(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), true);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->want().num_pieces, 6);
	TEST_EQUAL(p->have_want().num_pieces, 0);

	// un-filtering the (now actually had) piece should give us a wanted+had
	// piece back.
	p->set_piece_priority(1_piece, top_priority);

	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->have_want().num_pieces, 1);
}

// same as above but un-filters before the final block completes, exercising
// the symmetric path in set_piece_priority().
TORRENT_TEST(set_piece_priority_passed_hash_check_unfilter)
{
	auto p = setup_picker("1111111", "       ", "", "0700000");

	p->piece_passed(1_piece);
	p->set_piece_priority(1_piece, dont_download);

	TEST_EQUAL(p->have_piece(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->want().num_pieces, 6);
	TEST_EQUAL(p->have_want().num_pieces, 0);

	// un-filter while the piece is still in transient state. the counter
	// decrement must come out of m_num_have_filtered (not m_num_filtered)
	// to match the increment from the filter call above.
	p->set_piece_priority(1_piece, top_priority);

	TEST_EQUAL(p->have_piece(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->have_want().num_pieces, 1);

	// finally complete the last write; piece_flushed() runs on the back
	// of mark_as_finished because passed_hash_check is set.
	p->mark_as_finished({1_piece, 3}, &tmp1);
	TEST_EQUAL(p->is_piece_flushed(1_piece), true);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->have_want().num_pieces, 1);
}

// covers the case where the piece hash comes first, then the flushed blocks
TORRENT_TEST(set_piece_priority_passed_hash_check_bulk_filter)
{
	auto p = setup_picker("1111111", "       ", "", "7777777");

	// hash result for every piece arrives before the last block of each
	// piece has been flushed.
	for (auto i = 0_piece; i < piece_index_t(7); ++i)
		p->piece_passed(i);

	TEST_EQUAL(p->num_have(), 7);
	TEST_EQUAL(p->want().num_pieces, 7);
	TEST_EQUAL(p->have_want().num_pieces, 7);

	// bulk filter (matches torrent_handle::prioritize_pieces(all
	// dont_download))
	for (auto i = 0_piece; i < piece_index_t(7); ++i)
		p->set_piece_priority(i, dont_download);

	TEST_EQUAL(p->num_have(), 7);
	TEST_EQUAL(p->want().num_pieces, 0);
	TEST_EQUAL(p->have_want().num_pieces, 0);

	// finishing the last block of each piece must transition each one
	// through piece_flushed without disturbing the invariants.
	for (auto i = 0_piece; i < piece_index_t(7); ++i)
	{
		p->mark_as_finished({i, 3}, &tmp1);
		TEST_EQUAL(p->is_piece_flushed(i), true);
	}

	TEST_EQUAL(p->num_have(), 7);
	TEST_EQUAL(p->want().num_pieces, 0);
	TEST_EQUAL(p->have_want().num_pieces, 0);
}

// num_want_left() is the number of pieces we want and don't have. Strict
// end-game mode compares it against the number of partial pieces. Pieces we
// have must not be counted, whether they are filtered or not.
TORRENT_TEST(num_want_left_have_filtered)
{
	auto p = setup_picker("1111111", "***    ", "", "");
	TEST_EQUAL(p->num_want_left(), 4);

	// filtering pieces we have does not affect the number of pieces left
	p->set_piece_priority(0_piece, dont_download);
	p->set_piece_priority(1_piece, dont_download);
	TEST_EQUAL(p->num_want_left(), 4);
	TEST_EQUAL(p->want().num_pieces - p->have_want().num_pieces, 4);

	// filtering a piece we don't have does
	p->set_piece_priority(6_piece, dont_download);
	TEST_EQUAL(p->num_want_left(), 3);

	// completing a filtered piece doesn't change anything
	p->piece_flushed(6_piece);
	TEST_EQUAL(p->num_want_left(), 3);

	// completing a piece we want does
	p->piece_flushed(3_piece);
	TEST_EQUAL(p->num_want_left(), 2);
	TEST_EQUAL(p->want().num_pieces - p->have_want().num_pieces, 2);

	// un-filtering a piece we have
	p->set_piece_priority(0_piece, default_priority);
	TEST_EQUAL(p->num_want_left(), 2);

	// losing a filtered piece, and then wanting it again
	p->we_dont_have(1_piece);
	TEST_EQUAL(p->num_want_left(), 2);
	p->set_piece_priority(1_piece, default_priority);
	TEST_EQUAL(p->num_want_left(), 3);
	TEST_EQUAL(p->want().num_pieces - p->have_want().num_pieces, 3);
	TEST_CHECK(!p->is_finished());
}

TORRENT_TEST(piece_passed_causing_we_have)
{
	auto p = setup_picker("1111111", "*      ", "", "0700000");

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->have().num_pieces, 1);

	p->mark_as_finished({1_piece, 3}, &tmp1);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->have().num_pieces, 1);

	p->piece_passed(1_piece);
	TEST_EQUAL(p->num_have(), 2);
	TEST_EQUAL(p->have().num_pieces, 2);
}

TORRENT_TEST(break_one_seed)
{
	auto p = setup_picker("0000000", "*      ", "", "0700000");
	p->inc_refcount_all(&tmp1);
	p->inc_refcount_all(&tmp2);
	p->inc_refcount_all(&tmp3);

	TEST_EQUAL(p->piece_stats(0_piece).peer_count, 3);

	p->dec_refcount(0_piece, &tmp1);

	TEST_EQUAL(p->piece_stats(0_piece).peer_count, 2);
	TEST_EQUAL(p->piece_stats(1_piece).peer_count, 3);
	TEST_EQUAL(p->piece_stats(2_piece).peer_count, 3);
	TEST_EQUAL(p->piece_stats(3_piece).peer_count, 3);
}

TORRENT_TEST(we_dont_have2)
{
	auto p = setup_picker("1111111", "* *    ", "1101111", "");
	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->have_piece(2_piece), true);
	TEST_EQUAL(p->num_have(), 2);
	TEST_EQUAL(p->have().num_pieces, 2);
	TEST_EQUAL(p->have_want().num_pieces, 1);
	TEST_EQUAL(p->want().num_pieces, 6);

	p->we_dont_have(0_piece);

	TEST_EQUAL(p->have_piece(0_piece), false);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->have_piece(2_piece), true);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->have().num_pieces, 1);
	TEST_EQUAL(p->have_want().num_pieces, 0);

	p = setup_picker("1111111", "* *    ", "1101111", "");
	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->have_piece(2_piece), true);
	TEST_EQUAL(p->num_have(), 2);
	TEST_EQUAL(p->have().num_pieces, 2);
	TEST_EQUAL(p->have_want().num_pieces, 1);
	TEST_EQUAL(p->want().num_pieces, 6);

	p->we_dont_have(2_piece);

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->have_piece(2_piece), false);
	TEST_EQUAL(p->num_have(), 1);
	TEST_EQUAL(p->have().num_pieces, 1);
	TEST_EQUAL(p->have_want().num_pieces, 1);
	TEST_EQUAL(p->want().num_pieces, 6);
}

TORRENT_TEST(dont_have_but_passed_hash_check)
{
	auto p = setup_picker("1111111", "* *    ", "1101111", "0200000");

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->is_piece_flushed(0_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);

	p->piece_passed(1_piece);

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);

	p->we_dont_have(1_piece);

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);
}

TORRENT_TEST(dont_have_downloading_piece)
{
	// piece 1 has one finished block, the rest are open, so it's in the
	// downloading state and still listed in the picker. Its higher
	// availability keeps it out of the first slot of the piece list
	auto p = setup_picker("1211111", "       ", "", "0100000");

	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->is_downloaded({1_piece, 0}), true);

	// picking rebuilds the piece list, clearing the dirty flag
	pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);

	p->we_dont_have(1_piece);

	TEST_EQUAL(p->is_downloaded({1_piece, 0}), false);
	TEST_EQUAL(p->num_have(), 0);

	// a piece listed twice would have its blocks picked twice
	auto const all =
		pick_pieces(p, "*******", 8 * blocks_per_piece, 0, nullptr, options, empty_vector);
	TEST_EQUAL(int(all.size()), 7 * blocks_per_piece);

	// filtering removes the piece from wherever p.index says it is. If that's
	// the wrong slot, another piece goes missing and piece 1 stays pickable
	p->set_piece_priority(1_piece, dont_download);
	auto const picked =
		pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr, options, empty_vector);
	TEST_EQUAL(int(picked.size()), 6 * blocks_per_piece);
	for (auto const& b : picked)
		TEST_CHECK(b.piece_index != 1_piece);
}

TORRENT_TEST(dont_have_requested_piece)
{
	// the higher availability keeps piece 2 out of the first slot of the
	// piece list
	auto p = setup_picker("1121111", "       ", "", "");

	TEST_CHECK(p->mark_as_downloading({2_piece, 0}, &tmp1));
	TEST_CHECK(p->mark_as_downloading({2_piece, 1}, &tmp1));

	pick_pieces(p, "*******", 1, 0, nullptr, options, empty_vector);

	p->we_dont_have(2_piece);

	TEST_EQUAL(p->is_requested({2_piece, 0}), false);
	TEST_EQUAL(p->is_requested({2_piece, 1}), false);

	auto const all =
		pick_pieces(p, "*******", 8 * blocks_per_piece, 0, nullptr, options, empty_vector);
	TEST_EQUAL(int(all.size()), 7 * blocks_per_piece);

	p->set_piece_priority(2_piece, dont_download);
	auto const picked =
		pick_pieces(p, "*******", 7 * blocks_per_piece, 0, nullptr, options, empty_vector);
	TEST_EQUAL(int(picked.size()), 6 * blocks_per_piece);
	for (auto const& b : picked)
		TEST_CHECK(b.piece_index != 2_piece);
}

TORRENT_TEST(write_failed)
{
	auto p = setup_picker("1111111", "* *    ", "1101111", "0200000");

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);

	p->piece_passed(1_piece);

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), true);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);

	p->mark_as_writing({1_piece, 0}, &tmp1);
	p->write_failed({1_piece, 0});

	TEST_EQUAL(p->have_piece(0_piece), true);
	TEST_EQUAL(p->have_piece(1_piece), false);
	TEST_EQUAL(p->is_piece_flushed(1_piece), false);

	// make sure write_failed() and lock_piece() actually
	// locks the piece, and that it won't be picked.
	// also make sure restore_piece() unlocks it and makes
	// it available for picking again.

	auto picked = pick_pieces(p, " *     ", 1, blocks_per_piece, nullptr);
	TEST_EQUAL(picked.size(), 0);

	p->restore_piece(1_piece);

	picked = pick_pieces(p, " *     ", 1, blocks_per_piece, nullptr);
	TEST_EQUAL(picked.size(), blocks_per_piece);

	// locking pieces only works on partial pieces
	p->mark_as_writing({1_piece, 0}, &tmp1);
	p->lock_piece(1_piece);

	picked = pick_pieces(p, " *     ", 1, blocks_per_piece, nullptr);
	TEST_EQUAL(picked.size(), 0);
}

TORRENT_TEST(write_failed_clear_piece)
{
	auto p = setup_picker("1111111", "* *    ", "1101111", "");

	auto stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.downloading, 0);

	p->mark_as_writing({1_piece, 0}, &tmp1);

	stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.downloading, 1);

	p->write_failed({1_piece, 0});

	// even though there are no blocks left outstanding for this piece,
	// it must stay locked and tracked as downloading until restore_piece()
	// is called. Otherwise it would become pickable again before the disk
	// thread has finished discarding the failed write, racing a fresh
	// download of the same piece against that cleanup.
	stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.downloading, 1);
	auto const picked = pick_pieces(p, " *     ", 1, blocks_per_piece, nullptr);
	TEST_EQUAL(int(picked.size()), 0);

	p->restore_piece(1_piece);

	stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.downloading, 0);
}

TORRENT_TEST(write_failed_restore_remark_requested_blocks)
{
	auto p = setup_picker("1111111", "* *    ", "1101111", "");

	p->mark_as_downloading({1_piece, 1}, &tmp1);
	p->mark_as_writing({1_piece, 0}, &tmp2);
	p->write_failed({1_piece, 0});
	p->restore_piece(1_piece);

	// tmp1 still has block 1 in its download queue, the torrent registers it
	// with the picker again (mark_queued_blocks_downloading())
	TEST_CHECK(!p->is_requested({1_piece, 1}));
	p->mark_as_downloading({1_piece, 1}, &tmp1);

	TEST_CHECK(p->is_requested({1_piece, 1}));
	TEST_EQUAL(p->num_peers({1_piece, 1}), 1);
	TEST_CHECK(!p->is_downloaded({1_piece, 0}));

	auto const picked = pick_pieces(p, " *     ", blocks_per_piece, 0, &tmp3);
	TEST_EQUAL(int(picked.size()), blocks_per_piece - 1);
	for (auto const& b : picked)
		TEST_CHECK(b != piece_block(1_piece, 1));

	p->abort_download({1_piece, 1}, &tmp1);
	TEST_CHECK(!p->is_requested({1_piece, 1}));
}

TORRENT_TEST(mark_as_canceled)
{
	auto p = setup_picker("1111111", "* *    ", "1101111", "");

	auto stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.downloading, 0);

	p->mark_as_writing({1_piece, 0}, &tmp1);

	stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.downloading, 1);

	p->mark_as_canceled({1_piece, 0}, &tmp1);
	stat = p->piece_stats(1_piece);
	TEST_EQUAL(stat.downloading, 0);
}

TORRENT_TEST(get_download_queue)
{
	auto picker = setup_picker("1111111", "       ", "1101111", "0327000");

	auto const downloads = picker->get_download_queue();

	// the download queue should have piece 1, 2 and 3 in it
	TEST_EQUAL(downloads.size(), 3);

	TEST_EQUAL(std::count_if(downloads.begin(), downloads.end()
		, [](piece_picker::downloading_piece const& p) { return p.index == 1_piece; }), 1);
	TEST_EQUAL(std::count_if(downloads.begin(), downloads.end()
		, [](piece_picker::downloading_piece const& p) { return p.index == 2_piece; }), 1);
	TEST_EQUAL(std::count_if(downloads.begin(), downloads.end()
		, [](piece_picker::downloading_piece const& p) { return p.index == 3_piece; }), 1);
}

TORRENT_TEST(get_download_queue_size)
{
	auto p = setup_picker("1111111", "       ", "1111111", "0327ff0");

	TEST_EQUAL(p->get_download_queue_size(), 5);

	p->set_piece_priority(1_piece, dont_download);

	int partial;
	int full;
	int finished;
	int zero_prio;
	p->get_download_queue_sizes(&partial, &full, &finished, &zero_prio);

	TEST_EQUAL(partial, 2);
	TEST_EQUAL(full, 0);
	TEST_EQUAL(finished, 2);
	TEST_EQUAL(zero_prio, 1);
}

TORRENT_TEST(reprioritize_downloading)
{
	auto p = setup_picker("1111111", "       ", "", "");
	bool ret;

	ret = p->mark_as_downloading({0_piece, 0}, tmp_peer);
	TEST_EQUAL(ret, true);
	p->mark_as_finished({0_piece, 1}, tmp_peer);
	ret = p->mark_as_writing({0_piece, 2}, tmp_peer);
	TEST_EQUAL(ret, true);

	// make sure we pick the partial piece (i.e. piece 0)
	TEST_EQUAL(test_pick(p, piece_picker::rarest_first | piece_picker::prioritize_partials), 0_piece);

	// set the priority of the piece to 0 (while downloading it)
	ret = p->set_piece_priority(0_piece, dont_download);
	TEST_EQUAL(ret, true);

	// make sure we _DON'T_ pick the partial piece, since it has priority zero
	piece_index_t const picked_piece = test_pick(p, piece_picker::rarest_first
		| piece_picker::prioritize_partials);
	TEST_NE(picked_piece, piece_index_t(-1));
	TEST_NE(picked_piece, 0_piece);

	// set the priority of the piece back to 1. It should now be the best pick
	// again (since it's partial)
	ret = p->set_piece_priority(0_piece, low_priority);
	TEST_EQUAL(ret, true);

	// make sure we pick the partial piece
	TEST_EQUAL(test_pick(p, piece_picker::rarest_first
		| piece_picker::prioritize_partials), 0_piece);
}

TORRENT_TEST(reprioritize_fully_downloading)
{
	auto p = setup_picker("1111111", "       ", "", "");
	bool ret;

	for (int i = 0; i < blocks_per_piece; ++i)
	{
		ret = p->mark_as_downloading(piece_block(0_piece, i), tmp_peer);
		TEST_EQUAL(ret, true);
	}

	// make sure we _DON'T_ pick the downloading piece
	{
		piece_index_t const picked_piece = test_pick(p, piece_picker::rarest_first
			| piece_picker::prioritize_partials);
		TEST_NE(picked_piece, piece_index_t(-1));
		TEST_NE(picked_piece, 0_piece);
	}

	// set the priority of the piece to 0 (while downloading it)
	ret = p->set_piece_priority(0_piece, dont_download);
	TEST_EQUAL(ret, true);

	// make sure we still _DON'T_ pick the downloading piece
	{
		piece_index_t const picked_piece = test_pick(p, piece_picker::rarest_first
			| piece_picker::prioritize_partials);
		TEST_NE(picked_piece, piece_index_t(-1));
		TEST_NE(picked_piece, 0_piece);
	}

	// set the priority of the piece back to 1. It should now be the best pick
	// again (since it's partial)
	ret = p->set_piece_priority(0_piece, low_priority);
	TEST_EQUAL(ret, true);

	// make sure we still _DON'T_ pick the downloading piece
	{
		piece_index_t const picked_piece = test_pick(p, piece_picker::rarest_first
			| piece_picker::prioritize_partials);
		TEST_NE(picked_piece, piece_index_t(-1));
		TEST_NE(picked_piece, 0_piece);
	}
}

TORRENT_TEST(download_filtered_piece)
{
	auto p = setup_picker("1111111", "       ", "", "");
	bool ret;

	// set the priority of the piece to 0
	ret = p->set_piece_priority(0_piece, dont_download);
	TEST_EQUAL(ret, true);

	// make sure we _DON'T_ pick piece 0
	{
		piece_index_t const picked_piece = test_pick(p, piece_picker::rarest_first
			| piece_picker::prioritize_partials);
		TEST_NE(picked_piece, piece_index_t(-1));
		TEST_NE(picked_piece, 0_piece);
	}

	// then mark it for downloading
	ret = p->mark_as_downloading({0_piece, 0}, tmp_peer);
	TEST_EQUAL(ret, true);
	p->mark_as_finished({0_piece, 1}, tmp_peer);
	ret = p->mark_as_writing({0_piece, 2}, tmp_peer);
	TEST_EQUAL(ret, true);

	{
		// we still should not pick it
		piece_index_t const picked_piece = test_pick(p, piece_picker::rarest_first
			| piece_picker::prioritize_partials);
		TEST_NE(picked_piece, piece_index_t(-1));
		TEST_NE(picked_piece, 0_piece);
	}

	// set the priority of the piece back to 1. It should now be the best pick
	// again (since it's partial)
	ret = p->set_piece_priority(0_piece, low_priority);
	TEST_EQUAL(ret, true);

	// make sure we pick piece 0
	TEST_EQUAL(test_pick(p, piece_picker::rarest_first | piece_picker::prioritize_partials), 0_piece);
}

TORRENT_TEST(set_pad_bytes)
{
	auto p = setup_picker("1111111", "       ", "4444444", "");
	p->set_pad_bytes(2_piece, 0x4000);

	bool const ret = p->mark_as_downloading({2_piece, 1}, tmp_peer);
	TEST_EQUAL(ret, true);

	auto const dl = p->get_download_queue();

	TEST_EQUAL(dl.size(), 1);
	TEST_EQUAL(dl[0].finished, 1);
	TEST_EQUAL(dl[0].writing, 0);
	TEST_EQUAL(dl[0].requested, 1);
	TEST_EQUAL(dl[0].index, 2_piece);

	auto const blocks = p->blocks_for_piece(dl[0]);
	TEST_EQUAL(blocks[0].state, piece_picker::block_info::state_none);
	TEST_EQUAL(blocks[1].state, piece_picker::block_info::state_requested);
	TEST_EQUAL(blocks[2].state, piece_picker::block_info::state_none);
	TEST_EQUAL(blocks[3].state, piece_picker::block_info::state_finished);
}

TORRENT_TEST(set_pad_bytes_short_last_piece)
{
	// the last piece is shorter than a full piece (2 blocks instead of 4)
	// and its last block is a pad block. add_download_piece() must use the
	// actual number of blocks in this short piece, not the nominal
	// per-piece block count, to tell payload blocks from pad blocks.
	auto p = std::make_shared<piece_picker>(
		std::int64_t(default_piece_size) + 2 * default_block_size, default_piece_size);
	p->set_pad_bytes(1_piece, default_block_size);

	bool const ret = p->mark_as_downloading({1_piece, 0}, tmp_peer);
	TEST_EQUAL(ret, true);

	auto const dl = p->get_download_queue();

	TEST_EQUAL(dl.size(), 1);
	TEST_EQUAL(dl[0].finished, 1);
	TEST_EQUAL(dl[0].writing, 0);
	TEST_EQUAL(dl[0].requested, 1);
	TEST_EQUAL(dl[0].index, 1_piece);

	auto const blocks = p->blocks_for_piece(dl[0]);
	TEST_EQUAL(blocks.size(), 2);
	TEST_EQUAL(blocks[0].state, piece_picker::block_info::state_requested);
	TEST_EQUAL(blocks[1].state, piece_picker::block_info::state_finished);
}

TORRENT_TEST(set_pad_bytes_overflow)
{
	int const ps = file_storage::max_piece_size;
	auto p = setup_picker("11111111111", "           ", "44444444444", "", ps);
	p->set_pad_bytes(0_piece, ps - 1);
	p->set_pad_bytes(2_piece, ps - 1);
	p->set_pad_bytes(4_piece, ps - 1);
	p->set_pad_bytes(6_piece, ps - 1);

	TEST_EQUAL(p->want().pad_bytes, std::int64_t(ps - 1) * 4);
}

TORRENT_TEST(pad_bytes_in_piece_bytes)
{
	for (int i = 1; i < 10; ++i)
	{
		auto p = setup_picker("1111111", "       ", "4444444", "");
		p->set_pad_bytes(2_piece, i);
		TEST_EQUAL(p->pad_bytes_in_piece(0_piece), 0);
		TEST_EQUAL(p->pad_bytes_in_piece(1_piece), 0);
		TEST_EQUAL(p->pad_bytes_in_piece(2_piece), i);
	}
}

namespace libtorrent {
namespace {

bool operator==(piece_count const& lhs, piece_count const& rhs)
{
	return std::tie(lhs.num_pieces, lhs.pad_bytes, lhs.last_piece)
		== std::tie(rhs.num_pieces, rhs.pad_bytes, rhs.last_piece);
}

}
} // libtorrent namespace

TORRENT_TEST(num_pad_bytes_want)
{
	auto p = setup_picker("111", "   ", "444", "");
	TEST_CHECK((p->want() == piece_count{3, 0, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0, true}));
	p->set_pad_bytes(2_piece, 1);
	TEST_CHECK((p->want() == piece_count{3, 1, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 1, true}));
	p->set_pad_bytes(1_piece, 2);
	TEST_CHECK((p->want() == piece_count{3, 3, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 3, true}));
	p->set_pad_bytes(0_piece, 0x4000);
	TEST_CHECK((p->want() == piece_count{3, 0x4003, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x4003, true}));
}

TORRENT_TEST(num_pad_bytes_want_filter)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_piece_priority(1_piece, dont_download);
	TEST_CHECK((p->want() == piece_count{2, 0, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0, true}));
	p->set_pad_bytes(2_piece, 1);
	TEST_CHECK((p->want() == piece_count{2, 1, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 1, true}));
	p->set_pad_bytes(1_piece, 2);
	TEST_CHECK((p->want() == piece_count{2, 1, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 3, true}));
	p->set_pad_bytes(0_piece, 0x4000);
	TEST_CHECK((p->want() == piece_count{2, 0x4001, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{0, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x4003, true}));
}

TORRENT_TEST(num_pad_bytes_want_have)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->piece_flushed(1_piece);
	TEST_CHECK((p->want() == piece_count{3, 0, true}));
	TEST_CHECK((p->have_want() == piece_count{1, 0, false}));
	TEST_CHECK((p->have() == piece_count{1, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0, true}));
	p->set_pad_bytes(2_piece, 1);
	TEST_CHECK((p->want() == piece_count{3, 1, true}));
	TEST_CHECK((p->have_want() == piece_count{1, 0, false}));
	TEST_CHECK((p->have() == piece_count{1, 0, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 1, true}));
	p->set_pad_bytes(1_piece, 2);
	TEST_CHECK((p->want() == piece_count{3, 3, true}));
	TEST_CHECK((p->have_want() == piece_count{1, 2, false}));
	TEST_CHECK((p->have() == piece_count{1, 2, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 3, true}));
	p->set_pad_bytes(0_piece, 0x4000);
	TEST_CHECK((p->want() == piece_count{3, 0x4003, true}));
	TEST_CHECK((p->have_want() == piece_count{1, 2, false}));
	TEST_CHECK((p->have() == piece_count{1, 2, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x4003, true}));
}

TORRENT_TEST(num_pad_bytes_we_have)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_pad_bytes(2_piece, 1);
	p->set_pad_bytes(1_piece, 2);
	p->set_pad_bytes(0_piece, 0x4000);

	p->piece_flushed(1_piece);
	TEST_CHECK((p->want() == piece_count{3, 0x4003, true}));
	TEST_CHECK((p->have_want() == piece_count{1, 2, false}));
	TEST_CHECK((p->have() == piece_count{1, 2, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x4003, true}));
}

TORRENT_TEST(num_pad_bytes_dont_want_have)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_pad_bytes(2_piece, 1);
	p->set_pad_bytes(1_piece, 2);
	p->set_pad_bytes(0_piece, 0x4000);

	p->set_piece_priority(1_piece, dont_download);
	p->piece_flushed(1_piece);
	TEST_CHECK((p->want() == piece_count{2, 0x4001, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{1, 2, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x4003, true}));
}

TORRENT_TEST(num_pad_bytes_have_dont_want)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_pad_bytes(2_piece, 1);
	p->set_pad_bytes(1_piece, 2);
	p->set_pad_bytes(0_piece, 0x4000);

	p->piece_flushed(1_piece);
	p->set_piece_priority(1_piece, dont_download);
	TEST_CHECK((p->want() == piece_count{2, 0x4001, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{1, 2, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x4003, true}));
}

TORRENT_TEST(have_dont_want_pad_bytes)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->piece_flushed(1_piece);
	p->set_piece_priority(1_piece, dont_download);
	p->set_pad_bytes(2_piece, 1);
	p->set_pad_bytes(1_piece, 2);
	p->set_pad_bytes(0_piece, 0x4000);

	TEST_CHECK((p->want() == piece_count{2, 0x4001, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{1, 2, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x4003, true}));
}

TORRENT_TEST(pad_bytes_have)
{
	{
		auto p = setup_picker("1111111", "       ", "4444444", "");
		p->set_pad_bytes(2_piece, 10);
		TEST_CHECK(!p->is_piece_flushed(0_piece));
		TEST_CHECK(!p->is_piece_flushed(1_piece));
		TEST_CHECK(!p->is_piece_flushed(2_piece));
		TEST_CHECK(!p->is_piece_flushed(3_piece));
	}

	{
		auto p = setup_picker("1111111", "       ", "4444444", "");
		p->set_pad_bytes(2_piece, default_block_size);
		TEST_CHECK(!p->is_piece_flushed(0_piece));
		TEST_CHECK(!p->is_piece_flushed(1_piece));
		TEST_CHECK(!p->is_piece_flushed(2_piece));
		TEST_CHECK(!p->is_piece_flushed(3_piece));
	}

	{
		auto p = setup_picker("1111111", "       ", "4444444", "");
		p->set_pad_bytes(2_piece, blocks_per_piece * default_block_size);
		TEST_CHECK(!p->is_piece_flushed(0_piece));
		TEST_CHECK(!p->is_piece_flushed(1_piece));
		TEST_CHECK(p->is_piece_flushed(2_piece));
		TEST_CHECK(!p->is_piece_flushed(3_piece));
	}

	{
		auto p = setup_picker("1111111", "       ", "4444444", "");
		p->set_pad_bytes(2_piece, blocks_per_piece * default_block_size);
		p->set_pad_bytes(1_piece, default_block_size);
		TEST_CHECK(!p->is_piece_flushed(0_piece));
		TEST_CHECK(!p->is_piece_flushed(1_piece));
		TEST_CHECK(p->is_piece_flushed(2_piece));
		TEST_CHECK(!p->is_piece_flushed(3_piece));
	}
}

TORRENT_TEST(invalid_piece_size)
{
	int const num_pieces = 100;
	// one byte is enough to require one more block
	{
		int const piece_size =default_block_size * piece_picker::max_blocks_per_piece + 1;
		TEST_THROW(piece_picker(std::int64_t(num_pieces) * piece_size, piece_size));
	}

	// a full block will (obviously) also exceed the limit
	{
		int const piece_size =default_block_size * (piece_picker::max_blocks_per_piece + 1);
		TEST_THROW(piece_picker(std::int64_t(num_pieces) * piece_size, piece_size));
	}

	// exactly the limit should be no problem
	{
		int const piece_size =default_block_size * piece_picker::max_blocks_per_piece;
		piece_picker p(std::int64_t(num_pieces) * piece_size, piece_size);
	}
}

TORRENT_TEST(mark_as_pad_pick_more_than_one_block)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_pad_bytes(2_piece, 0x4100);

	std::vector<piece_block> picked = pick_pieces(p, "  *", 4, 0, nullptr
		, options, empty_vector);

	TEST_CHECK(verify_pick(p, picked));
	TEST_EQUAL(picked.size(), 3);
	TEST_CHECK((picked[0] == piece_block{2_piece, 0}));
	TEST_CHECK((picked[1] == piece_block{2_piece, 1}));
	TEST_CHECK((picked[2] == piece_block{2_piece, 2}));
	// notably, block (2,2) should not be picked
}

TORRENT_TEST(mark_as_pad_pick_full_piece)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_pad_bytes(2_piece, default_piece_size);

	std::vector<piece_block> picked = pick_pieces(p, " **", 8, 0, nullptr
		, options, empty_vector);

	TEST_CHECK(verify_pick(p, picked));
	TEST_EQUAL(picked.size(), 4);
	TEST_CHECK((picked[0] == piece_block{1_piece, 0}));
	TEST_CHECK((picked[1] == piece_block{1_piece, 1}));
	TEST_CHECK((picked[2] == piece_block{1_piece, 2}));
	TEST_CHECK((picked[3] == piece_block{1_piece, 3}));
	// notably, nothing is picked from piece 2
}

TORRENT_TEST(mark_as_pad_pick_less_than_one_block)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_pad_bytes(2_piece, 0x100);

	std::vector<piece_block> picked = pick_pieces(p, "  *", 4, 0, nullptr
		, options, empty_vector);

	TEST_CHECK(verify_pick(p, picked));
	TEST_EQUAL(picked.size(), 4);
	TEST_CHECK((picked[0] == piece_block{2_piece, 0}));
	TEST_CHECK((picked[1] == piece_block{2_piece, 1}));
	TEST_CHECK((picked[2] == piece_block{2_piece, 2}));
	TEST_CHECK((picked[3] == piece_block{2_piece, 3}));
	// notably, block (2,2) *is* picked
}

TORRENT_TEST(mark_as_pad_pick_exactly_one_block)
{
	auto p = setup_picker("111", "   ", "444", "");
	p->set_pad_bytes(2_piece, 0x4000);

	std::vector<piece_block> picked = pick_pieces(p, "  *", 4, 0, nullptr
		, options, empty_vector);

	TEST_CHECK(verify_pick(p, picked));
	TEST_EQUAL(picked.size(), 3);
	TEST_CHECK((picked[0] == piece_block{2_piece, 0}));
	TEST_CHECK((picked[1] == piece_block{2_piece, 1}));
	TEST_CHECK((picked[2] == piece_block{2_piece, 2}));
	// notably, block (2,2) should not be picked
}

TORRENT_TEST(mark_as_pad_pick_short_last_piece)
{
	auto p = std::make_shared<piece_picker>(
		3 * default_piece_size - default_block_size, default_piece_size);
	p->inc_refcount(0_piece, &tmp0);
	p->inc_refcount(1_piece, &tmp0);
	p->inc_refcount(2_piece, &tmp0);

	p->set_pad_bytes(2_piece, 0x400);

	std::vector<piece_block> picked = pick_pieces(p, "  *", 4, 0, nullptr
		, options, empty_vector);

	TEST_CHECK(verify_pick(p, picked));
	TEST_EQUAL(picked.size(), 3);
	TEST_CHECK((picked[0] == piece_block{2_piece, 0}));
	TEST_CHECK((picked[1] == piece_block{2_piece, 1}));
	TEST_CHECK((picked[2] == piece_block{2_piece, 2}));
	// there is no block 3 in this piece
}

TORRENT_TEST(mark_as_pad_pick_short_last_piece_prefer_contiguous)
{
	auto p = std::make_shared<piece_picker>(
		3 * default_piece_size - default_block_size, default_piece_size);
	p->inc_refcount(0_piece, &tmp0);
	p->inc_refcount(1_piece, &tmp0);
	p->inc_refcount(2_piece, &tmp0);

	p->set_pad_bytes(2_piece, 0x400);

	std::vector<piece_block> picked = pick_pieces(p, "***", 12, 12, nullptr
		, options, empty_vector);

	TEST_CHECK(verify_pick(p, picked));
	TEST_EQUAL(picked.size(), 11);
	std::sort(picked.begin(), picked.end());
	TEST_CHECK((picked[0] == piece_block{0_piece, 0}));
	TEST_CHECK((picked[1] == piece_block{0_piece, 1}));
	TEST_CHECK((picked[2] == piece_block{0_piece, 2}));
	TEST_CHECK((picked[3] == piece_block{0_piece, 3}));
	TEST_CHECK((picked[4] == piece_block{1_piece, 0}));
	TEST_CHECK((picked[5] == piece_block{1_piece, 1}));
	TEST_CHECK((picked[6] == piece_block{1_piece, 2}));
	TEST_CHECK((picked[7] == piece_block{1_piece, 3}));
	TEST_CHECK((picked[8] == piece_block{2_piece, 0}));
	TEST_CHECK((picked[9] == piece_block{2_piece, 1}));
	TEST_CHECK((picked[10] == piece_block{2_piece, 2}));
	// there is no block 3 in this piece
}

//#error test with odd block sizes
TORRENT_TEST(pad_blocks_some_wanted_odd_blocks)
{
	int const piece_size = default_block_size / 3;
	auto p = std::make_shared<piece_picker>(
		3 * piece_size, piece_size);

	p->piece_flushed(1_piece);
	p->set_piece_priority(1_piece, dont_download);
	p->set_pad_bytes(2_piece, 1);
	p->set_pad_bytes(1_piece, 2);
	p->set_pad_bytes(0_piece, 0x1400);

	TEST_CHECK((p->want() == piece_count{2, 0x1401, true}));
	TEST_CHECK((p->have_want() == piece_count{0, 0, false}));
	TEST_CHECK((p->have() == piece_count{1, 2, false}));
	TEST_CHECK((p->all_pieces() == piece_count{3, 0x1403, true}));
}

TORRENT_TEST(mark_as_pad_downloading)
{
	auto p = setup_picker("1111111", "       ", "4444444", "");
	p->set_pad_bytes(2_piece, 0x4000);

	bool const ret = p->mark_as_downloading({2_piece, 3}, tmp_peer);
	TEST_EQUAL(ret, false);
	TEST_CHECK(p->get_download_queue().empty());
	TEST_CHECK(!p->is_downloading(2_piece));
}

TORRENT_TEST(mark_as_pad_seeding)
{
	auto p = setup_picker("1", " ", "4", "");
	p->set_pad_bytes(0_piece, 0x4000 * 3);

	TEST_CHECK(!p->is_seeding());

	p->mark_as_finished({0_piece, 0}, tmp_peer);

	TEST_CHECK(!p->is_seeding());
	p->piece_passed(0_piece);
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(mark_as_pad_whole_piece_seeding)
{
	auto p = setup_picker("11", "  ", "44", "");
	p->set_pad_bytes(0_piece, 0x4000 * 4);
	TEST_CHECK(p->is_piece_flushed(0_piece));

	TEST_CHECK(!p->is_seeding());

	p->mark_as_finished({1_piece, 0}, nullptr);
	p->mark_as_finished({1_piece, 1}, nullptr);
	p->mark_as_finished({1_piece, 2}, nullptr);
	p->mark_as_finished({1_piece, 3}, nullptr);

	TEST_CHECK(!p->is_seeding());
	p->piece_passed(1_piece);
	TEST_CHECK(p->is_seeding());
}

TORRENT_TEST(pad_bytes_in_piece)
{
	auto p = setup_picker("11", "  ", "44", "");
	p->set_pad_bytes(0_piece, 0x4000 * 3);

	TEST_EQUAL(p->pad_bytes_in_piece(0_piece), 0x4000 * 3);
	TEST_EQUAL(p->pad_bytes_in_piece(1_piece), 0);
}

TORRENT_TEST(pad_bytes_in_last_piece)
{
	auto p = setup_picker("11", "  ", "44", "");
	p->set_pad_bytes(1_piece, 0x4000 * 3);

	TEST_EQUAL(p->pad_bytes_in_piece(1_piece), 0x4000 * 3);
	TEST_EQUAL(p->pad_bytes_in_piece(0_piece), 0);
}

namespace {
void validate_piece_count(piece_count const& c)
{
	// it's an impossible combination to have 0 pieces, but still have one of them be the last piece
	TEST_CHECK(!(c.num_pieces == 0 && c.last_piece == true));

	// if we have 0 pieces, we can't have any pad blocks either
	TEST_CHECK(!(c.num_pieces == 0 && c.pad_bytes > 0));

	// if we have all pieces, we must also have the last one
	TEST_CHECK(!(c.num_pieces == 4 && c.last_piece == false));
}

void validate_all_pieces(piece_count const& c)
{
	TEST_EQUAL(c.last_piece, true);
	TEST_EQUAL(c.num_pieces, 4);
	TEST_EQUAL(c.pad_bytes, 3 * 0x4000);
}

void validate_no_pieces(piece_count const& c)
{
	TEST_EQUAL(c.last_piece, false);
	TEST_EQUAL(c.num_pieces, 0);
	TEST_EQUAL(c.pad_bytes, 0);
}
}

TORRENT_TEST(pad_blocks_all_filtered)
{
	auto p = setup_picker("1111", "    ", "0000", "");
	p->set_pad_bytes(1_piece, 0x4000 * 2);
	p->set_pad_bytes(2_piece, 0x4000);

	validate_piece_count(p->all_pieces());
	validate_piece_count(p->have());
	validate_piece_count(p->have_want());
	validate_piece_count(p->want());

	validate_all_pieces(p->all_pieces());
	validate_no_pieces(p->have());
	validate_no_pieces(p->have_want());
	validate_no_pieces(p->want());
}

TORRENT_TEST(pad_blocks_all_wanted)
{
	auto p = setup_picker("1111", "    ", "4444", "");
	p->set_pad_bytes(1_piece, 0x4000 * 2);
	p->set_pad_bytes(2_piece, 0x4000);

	validate_piece_count(p->all_pieces());
	validate_piece_count(p->have());
	validate_piece_count(p->have_want());
	validate_piece_count(p->want());

	validate_all_pieces(p->all_pieces());
	validate_all_pieces(p->want());
	validate_no_pieces(p->have());
	validate_no_pieces(p->have_want());
}

TORRENT_TEST(pad_blocks_some_wanted)
{
	auto p = setup_picker("1111", "    ", "0404", "");
	p->set_pad_bytes(1_piece, 0x8000);
	p->set_pad_bytes(2_piece, 0x4000);

	validate_piece_count(p->all_pieces());
	validate_piece_count(p->have());
	validate_piece_count(p->have_want());
	validate_piece_count(p->want());

	validate_all_pieces(p->all_pieces());
	validate_no_pieces(p->have());
	validate_no_pieces(p->have_want());

	TEST_EQUAL(p->want().num_pieces, 2);
	TEST_EQUAL(p->want().last_piece, true);
	TEST_EQUAL(p->want().pad_bytes, 2 * 0x4000);
}

TORRENT_TEST(started_hash_job)
{
	auto p = setup_picker("1111", "    ", "0404", "");
	TEST_CHECK(!p->is_hashing(0_piece));
	TEST_CHECK(!p->is_hashing(1_piece));
	TEST_CHECK(!p->is_hashing(2_piece));
	TEST_CHECK(!p->is_hashing(3_piece));

	// we cannot start a hash job unless the block is also marked as downloading,
	// writing or finished
	p->mark_as_downloading(piece_block(0_piece, 0), tmp_peer);

	TEST_CHECK(!p->is_hashing(0_piece));
	TEST_CHECK(!p->is_hashing(1_piece));
	TEST_CHECK(!p->is_hashing(2_piece));
	TEST_CHECK(!p->is_hashing(3_piece));

	p->started_hash_job(0_piece);
	TEST_CHECK(p->is_hashing(0_piece));
	TEST_CHECK(!p->is_hashing(1_piece));
	TEST_CHECK(!p->is_hashing(2_piece));
	TEST_CHECK(!p->is_hashing(3_piece));

	p->completed_hash_job(0_piece);
	TEST_CHECK(!p->is_hashing(0_piece));
	TEST_CHECK(!p->is_hashing(1_piece));
	TEST_CHECK(!p->is_hashing(2_piece));
	TEST_CHECK(!p->is_hashing(3_piece));
}

namespace {

std::vector<piece_block> full_piece(piece_index_t const p, int const blocks)
{
	std::vector<piece_block> ret;
	for (int i = 0;i < blocks; ++i)
		ret.push_back(piece_block(p, i));
	return ret;
}
void mark_downloading(std::shared_ptr<piece_picker> const& p, std::vector<piece_block> const blocks
	, torrent_peer* const peer, picker_options_t const opts)
{
	for (auto const& b : blocks)
		p->mark_as_downloading(b, peer, opts);
}
}

TORRENT_TEST(piece_extent_affinity)
{
	int const blocks = 64;
	// these are 2 extents. the first 4 pieces and the last 4 pieces
	auto const have_none = "        ";
	auto const have_all  = "********";

	auto p = setup_picker("33133233", have_none, "", "", blocks * default_block_size);

	std::vector<piece_block> picked = pick_pieces(p, have_all, blocks, 0, &tmp0
		, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(2_piece, blocks));
	mark_downloading(p, full_piece(2_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);

	// without the piece_extent_affinity, we would pick piece 5, because of
	// availability
	picked = pick_pieces(p, have_all, blocks, 0, &tmp1);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(5_piece, blocks));
	mark_downloading(p, full_piece(5_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);

	// with piece_extent_affinity, we would pick piece 0, because it's the same
	// extent as the piece we just picked
	picked = pick_pieces(p, have_all, blocks, 0, &tmp2, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(0_piece, blocks));
	mark_downloading(p, full_piece(0_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);

	// then we should pick piece 1
	picked = pick_pieces(p, have_all, blocks, 0, &tmp3, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(1_piece, blocks));
	mark_downloading(p, full_piece(1_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);

	// then we should pick piece 3. The last piece of the extent
	picked = pick_pieces(p, have_all, blocks, 0, &tmp4, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(3_piece, blocks));
	mark_downloading(p, full_piece(3_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);
}

TORRENT_TEST(piece_extent_affinity_priority)
{
	int const blocks = 64;
	auto const have_none = "        ";
	auto const have_all  = "********";

	auto p = setup_picker("33333233", have_none, "43444444", "", blocks * default_block_size);
	// we pick piece 2. Since piece 1 has a different priority this should not
	// create an affinity for the extent
	mark_downloading(p, full_piece(2_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);

	// so next piece to be picked will *not* be the extent, but piece 5, which
	// has the lowest availability

	std::vector<piece_block> picked = pick_pieces(p, have_all, blocks, 0, &tmp1
		, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(5_piece, blocks));
}

TORRENT_TEST(piece_extent_affinity_large_pieces)
{
	int const blocks = 256;
	auto const have_none = "        ";
	auto const have_all  = "********";

	auto p = setup_picker("33333233", have_none, "", "", blocks * default_block_size);
	// we pick piece 2. Since the pieces are so large (4 MiB), there is no
	// affinity for piece extents.
	mark_downloading(p, full_piece(2_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);

	// so next piece to be picked will *not* be the extent, but piece 5, which
	// has the next lowest availability
	std::vector<piece_block> picked = pick_pieces(p, have_all, blocks, 0, &tmp1
		, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(5_piece, blocks));
}

TORRENT_TEST(piece_extent_affinity_active_limit)
{
	// an extent is two pieces wide, 6 extents total.
	// make sure we limit the number of extents to 5
	int const blocks = 128;
	auto const have_none = "            ";

	auto p = setup_picker("333333333333", have_none, "444444444455", "", blocks * default_block_size);
	// open up the first 5 extents
	mark_downloading(p, full_piece(0_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(2_piece, blocks), &tmp1, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(4_piece, blocks), &tmp2, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(6_piece, blocks), &tmp3, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(8_piece, blocks), &tmp4, options | piece_picker::piece_extent_affinity);

	// this should not open up another extent. We should still have a bias
	// towards pieces 1, 3, 5, 7 and 9.
	mark_downloading(p, full_piece(10_piece, blocks), &tmp5, options | piece_picker::piece_extent_affinity);

	// a peer that only has piece 0, 1, 10, 11, will always pick 1, never 11,
	// even though 10 and 11 have higher priority

	std::vector<piece_block> picked = pick_pieces(p, "**        **", blocks, 0, &tmp1
		, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(1_piece, blocks));
}

TORRENT_TEST(piece_extent_affinity_clear_done)
{
	// an extent is two pieces wide, 7 extents total.
	// make sure we remove an active extent when we have all the pieces, and
	// allow a new extent to be added
	int const blocks = 128;
	auto const have_none = "              ";

	auto p = setup_picker("33333333333333", have_none, "44444444444455", "", blocks * default_block_size);
	// open up the first 5 extents
	mark_downloading(p, full_piece(0_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(2_piece, blocks), &tmp1, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(4_piece, blocks), &tmp2, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(6_piece, blocks), &tmp3, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(8_piece, blocks), &tmp4, options | piece_picker::piece_extent_affinity);

	// now all 5 extents are in use, if we finish a whole extent, it should be
	// removed from the list
	p->piece_flushed(0_piece);
	p->piece_flushed(1_piece);

	// we need to invoke the piece picker once to detect and reap this full
	// extent
	pick_pieces(p, "**************", blocks, 0, &tmp1, options | piece_picker::piece_extent_affinity);

	// this *should* open up another extent. We should still have a bias
	// towards pieces 1, 3, 5, 7 and 9.
	mark_downloading(p, full_piece(10_piece, blocks), &tmp5, options | piece_picker::piece_extent_affinity);

	// a peer that only has piece 10, 11, 12, 13 will always pick 11, since it's
	// part of an extent that was just opened, never 12 or 13 even though they
	// have higher priority
	std::vector<piece_block> picked = pick_pieces(p, "          ****", blocks, 0, &tmp1
		, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(11_piece, blocks));
}

TORRENT_TEST(piece_extent_affinity_no_duplicates)
{
	// an extent is 8 pieces wide, 3 extents total.
	// make sure that downloading pieces from the same extent don't create
	// multiple entries in the recent-extent list, but they all use a single
	// entry
	int const blocks = 32;
	auto const have_none = "                        ";

	auto p = setup_picker("333333333333333333333333", have_none
		, "444444444444444444444455", "", blocks * default_block_size);
	// download 5 pieces from the first extent
	mark_downloading(p, full_piece(0_piece, blocks), &tmp0, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(2_piece, blocks), &tmp1, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(4_piece, blocks), &tmp2, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(6_piece, blocks), &tmp3, options | piece_picker::piece_extent_affinity);
	mark_downloading(p, full_piece(1_piece, blocks), &tmp4, options | piece_picker::piece_extent_affinity);

	// since all these belong to the same extent (0), there should be a single
	// entry in the recent extent list. Make sure that it's possible to open up a
	// second extent, to show that all 5 entries weren't used up by 5 duplicates
	// of 0.
	// opens up extent 1
	mark_downloading(p, full_piece(8_piece, blocks), &tmp5, options | piece_picker::piece_extent_affinity);

	// now, from a peer that doesn't have anything from the first extent, still
	// pick from the second extent even though the last two pieces have higher
	// priority.
	std::vector<piece_block> picked = pick_pieces(p, "        ****************", blocks, 0, &tmp1
		, options | piece_picker::piece_extent_affinity);
	TEST_CHECK(verify_pick(p, picked));
	TEST_CHECK(picked == full_piece(9_piece, blocks));
}

TORRENT_TEST(piece_block_exported)
{
	// piece_block is part of the public API via picker_log_alert::blocks
	// ensure it's exported by using piece_block::invalid
	TEST_EQUAL(piece_block::invalid.piece_index, std::numeric_limits<piece_index_t>::max());
	TEST_EQUAL(piece_block::invalid.block_index, std::numeric_limits<int>::max());
}

// opening this many pieces is quadratic with the expensive invariant checks,
// and with libstdc++ debug iterators, where lower_bound() verifies the range
// is partitioned
#if !defined TORRENT_EXPENSIVE_INVARIANT_CHECKS && !defined _GLIBCXX_DEBUG
TORRENT_TEST(max_downloading_pieces)
{
	int constexpr limit = piece_picker::max_downloading_pieces;
	piece_picker p(std::int64_t(limit + 2) * default_block_size, default_block_size);
	p.inc_refcount_all(nullptr);

	for (piece_index_t i{0}; i < piece_index_t{limit}; ++i)
		TEST_CHECK(p.mark_as_downloading(piece_block(i, 0), nullptr));
	TEST_EQUAL(p.get_download_queue_size(), limit);

	piece_index_t const last{limit};
	TEST_CHECK(p.has_download_slot(piece_index_t{0}));
	TEST_CHECK(!p.has_download_slot(last));
	TEST_CHECK(!p.mark_as_downloading(piece_block(last, 0), nullptr));
	TEST_CHECK(!p.mark_as_writing(piece_block(last, 0), nullptr));
	p.mark_as_finished(piece_block(last, 0), nullptr);
	TEST_CHECK(!p.is_downloading(last));
	TEST_EQUAL(p.get_download_queue_size(), limit);

	// a slot is freed once a downloading piece is gone
	p.abort_download(piece_block(piece_index_t{0}, 0), nullptr);
	TEST_CHECK(p.has_download_slot(last));
	TEST_CHECK(p.mark_as_downloading(piece_block(last, 0), nullptr));
}
#endif

//TODO: 2 test picking with partial pieces and other peers present so that both
// backup_pieces and backup_pieces2 are used
