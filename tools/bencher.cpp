/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

// bencher - runs libtorrent's small, no-argument benchmarks under callgrind,
// dumping instruction and simulated cache/branch event counts for each one.
// Counting simulated events rather than timing makes the results independent
// of the machine and of other load on it. It's not meant to be run directly,
// run_bencher.py runs it under valgrind and turns the dumps into Bencher
// Metric Format (BMF) JSON for `bencher run --adapter json`.
// Expects to be run with tools/ as the working directory (this is how
// it's invoked from CI, which cd's into tools/ before running it).

#include "libtorrent/config.hpp"

#if !defined(__GNUC__) && !defined(__clang__)
// cppcheck-suppress preprocessorErrorDirective
#error \
	"do_not_optimize() relies on GNU inline asm to act as a compiler optimization barrier, and is only supported on GCC and clang"
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <valgrind/callgrind.h>

#include "libtorrent/announce_entry.hpp"
#include "libtorrent/aux_/announce_entry.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/aux_/listen_socket_handle.hpp"
#include "libtorrent/aux_/merkle.hpp"
#include "libtorrent/aux_/pe_crypto.hpp"
#include "libtorrent/aux_/peer_list.hpp"
#include "libtorrent/aux_/piece_picker.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/stat.hpp"
#include "libtorrent/aux_/torrent_peer.hpp"
#include "libtorrent/aux_/torrent_peer_allocator.hpp"
#include "libtorrent/aux_/tracker_list.hpp"
#include "libtorrent/bitfield.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/load_torrent.hpp"
#include "libtorrent/peer_connection_interface.hpp"
#include "libtorrent/peer_id.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/time.hpp"

namespace fs = std::filesystem;

// prevents the compiler from proving `value` is unused and eliding the
// computation that produced it. The empty asm block with an input
// constraint forces the compiler to materialize `value` (in a register
// or in memory) at this point, without emitting any real instruction.
// Adapted from the technique used by Google Benchmark's DoNotOptimize.
template <typename T>
inline void do_not_optimize(T const& value)
{
	asm volatile("" : : "r,m"(value) : "memory");
}

// identifies the callgrind dump holding a benchmark's event counts
struct measurement
{
	int dump = 0;
	int iterations = 0;
};

// callgrind numbers its dumps from 1
int next_dump = 1;

// the DH cost depends on the random secret, and piece_picker and peer_list
// eviction pick random positions. Reseeding before and after every benchmark
// keeps each benchmark, and the setup that follows it, independent of which
// benchmarks ran before it
void reseed_rng() { lt::aux::random_engine().seed(0x6c7b1d3e); }

// runs fun() under callgrind's event collection and dumps the counts. The
// counts are deterministic, and once warmed up, most operations cost the same
// on every call, so one measured call is enough. Operations whose cost varies
// between calls, because their state evolves or they draw random numbers,
// pass more iterations to report their average. Collection is off during the
// warm-up, but the cache simulation still runs, so the measured calls start
// with warm caches. Operations that are cheap enough for a few simulated
// cache or branch misses to dominate them, which depend on where code and
// data happen to land, are repeated within fun(). run_bencher.py enforces a
// minimum cost per call.
constexpr int varying_cost_iterations = 16;

template <typename Fun>
measurement analyze(Fun fun, int const iterations = 1)
{
	int const warmup = 3;

	reseed_rng();
	// one loop for both the warm-up and the measured calls, since fun() is
	// inlined into it. Separate loops would each have a copy of fun(), and
	// the measured copy would pay for cold code and an untrained branch
	// predictor
	for (int i = 0; i < warmup + iterations; ++i)
	{
		if (i == warmup)
		{
			CALLGRIND_ZERO_STATS;
			CALLGRIND_TOGGLE_COLLECT;
		}
		fun();
	}
	CALLGRIND_TOGGLE_COLLECT;
	CALLGRIND_DUMP_STATS;
	reseed_rng();
	return {next_dump++, iterations};
}

// prints which callgrind dump belongs to which benchmark, as JSON on stdout.
// run_bencher.py combines this with the dumps to produce Bencher Metric
// Format (BMF)
void print_manifest(lt::span<std::pair<char const*, measurement> const> benchmarks)
{
	std::cout << "[\n";
	for (int i = 0; i < int(benchmarks.size()); ++i)
	{
		auto const& [name, m] = benchmarks[i];
		std::cout << "  {\"name\": \"" << name << "\", \"dump\": " << m.dump
				  << ", \"iterations\": " << m.iterations << "}"
				  << (i + 1 == int(benchmarks.size()) ? "\n" : ",\n");
	}
	std::cout << "]\n";
}

std::vector<char> read_file(fs::path filename)
{
	std::ifstream in(filename, std::ios::binary | std::ios::ate);
	if (!in) throw std::runtime_error("could not open " + filename.string());

	auto const sz = in.tellg();
	if (sz < 0) throw std::runtime_error("could not determine size of " + filename.string());

	in.seekg(0);
	std::vector<char> buf(static_cast<std::size_t>(sz));
	if (!in.read(buf.data(), static_cast<std::streamsize>(buf.size())))
		throw std::runtime_error("could not read " + filename.string());

	return buf;
}

std::array<char const*, 4> const benchmark_cases = {{
	"base-v1.torrent",
	"base-v2.torrent",
	"many-pad-files.torrent",
	"duplicate-files.torrent",
}};

// piece_picker benchmarks. These target specific worst cases in
// src/piece_picker.cpp where an operation that looks local (touching one
// piece, or a peer with few pieces) actually costs O(num_pieces), so
// regressions there are easy to introduce without noticing in normal use.
// A pointer is used as the peer identity throughout; the picker never
// dereferences it outside of TORRENT_DEBUG_REFCOUNTS (off by default), so
// nullptr is a valid stand-in for a real aux::torrent_peer.
namespace pp_bench {

	using lt::counters;
	using lt::download_priority_t;
	using lt::piece_block;
	using lt::piece_index_t;
	using lt::typed_bitfield;
	using lt::aux::ipv4_peer;
	using lt::aux::piece_picker;

	constexpr int num_pieces = 100000;
	constexpr int piece_size = 4 * 16 * 1024; // 4 blocks per piece

	piece_picker make_picker()
	{
		return piece_picker(std::int64_t(num_pieces) * piece_size, piece_size);
	}

	// v2 torrents pad every file to a piece boundary. This is a torrent of
	// 1 MiB files (16 pieces each), each ending with one block of padding
	piece_picker make_padded_picker()
	{
		piece_picker p = make_picker();
		for (int i = 15; i < num_pieces; i += 16)
			p.set_pad_bytes(piece_index_t(i), 16 * 1024);
		return p;
	}

	// a bitfield with `k` bits set, spread evenly across the whole piece range,
	// rather than clustered, so scan cost doesn't depend on where in the range
	// the peer's pieces happen to fall
	typed_bitfield<piece_index_t> sparse_bits(int const k)
	{
		typed_bitfield<piece_index_t> bm(num_pieces, false);
		if (k <= 0) return bm;
		int const stride = std::max(1, num_pieces / k);
		int count = 0;
		for (int i = 0; i < num_pieces && count < k; i += stride, ++count)
			bm.set_bit(piece_index_t(i));
		return bm;
	}

	void run(std::vector<std::pair<char const*, measurement>>& results)
	{
		counters pc;
		std::vector<piece_index_t> const empty_suggested;
		lt::tcp::endpoint const endpoint;
		std::array<ipv4_peer, 8> peers = {{
			ipv4_peer(endpoint, false, {}),
			ipv4_peer(endpoint, false, {}),
			ipv4_peer(endpoint, false, {}),
			ipv4_peer(endpoint, false, {}),
			ipv4_peer(endpoint, false, {}),
			ipv4_peer(endpoint, false, {}),
			ipv4_peer(endpoint, false, {}),
			ipv4_peer(endpoint, false, {}),
		}};

		// picks with the defaults shared by every pick_pieces() benchmark below
		// (rarest-first, no suggestions, 20 connected peers). `picked` is
		// cleared rather than freed, so repeated calls across benchmark samples
		// don't pay for a reallocation that has nothing to do with what's
		// actually being measured.
		auto const pick = [&](piece_picker const& picker,
							  typed_bitfield<piece_index_t> const& bits,
							  int const num_blocks,
							  std::vector<piece_block>& picked) {
			picked.clear();
			picker.pick_pieces(bits,
				picked,
				num_blocks,
				0,
				nullptr,
				piece_picker::rarest_first,
				empty_suggested,
				20,
				pc);
		};
		auto const pick_partials = [&](piece_picker const& picker,
									   typed_bitfield<piece_index_t> const& bits,
									   int const num_blocks,
									   std::vector<piece_block>& picked) {
			picked.clear();
			picker.pick_pieces(bits,
				picked,
				num_blocks,
				0,
				nullptr,
				piece_picker::rarest_first | piece_picker::prioritize_partials,
				empty_suggested,
				20,
				pc);
			do_not_optimize(picked);
		};

		// scenario 1: inc_refcount()/dec_refcount() taking a peer's bitfield try
		// to avoid dirtying the picker by first counting set bits, capped at
		// min(50, bitmask.size()/2). That counting loop only stops early once it
		// *finds* the cap number of set bits, so a peer with fewer set bits than
		// the cap scans the entire bitmask before falling into the cheap
		// per-piece update path. Sweeping the set-bit count from far below to far
		// above the fixed cap of 50 shows the scan cost is flat with respect to
		// that constant -- it's driven by the piece count, not by where the
		// threshold happens to be drawn, so retuning "50" trades one O(n) path
		// for another rather than removing the O(n) cost.
		{
			struct pp_case
			{
				char const* name;
				int bits_set;
			};
			std::array<pp_case, 6> const cases{{
				{"piece picker: refcount bitfield, 1 bit set", 1},
				{"piece picker: refcount bitfield, 10 bits set", 10},
				{"piece picker: refcount bitfield, 49 bits set", 49},
				{"piece picker: refcount bitfield, 50 bits set", 50},
				{"piece picker: refcount bitfield, 200 bits set", 200},
				{"piece picker: refcount bitfield, 5000 bits set", 5000},
			}};
			for (auto const& c : cases)
			{
				piece_picker p = make_picker();
				auto const bits = sparse_bits(c.bits_set);
				results.emplace_back(c.name, analyze([&] {
					p.inc_refcount(bits, nullptr);
					p.dec_refcount(bits, nullptr);
				}));
			}
		}

		// scenario 2: pick_pieces()'s rarest-first scan walks the entire
		// pickable-piece list (m_pieces), testing each entry against the peer's
		// bitfield -- it never walks the peer's bitfield directly. A peer that
		// only has one piece therefore costs the same scan as a peer that has
		// almost everything, since the loop can't stop until it either satisfies
		// the block request or exhausts the list.
		{
			piece_picker p = make_picker();
			p.inc_refcount_all(nullptr); // a background seed, so every piece is pickable

			typed_bitfield<piece_index_t> sparse_peer(num_pieces, false);
			sparse_peer.set_bit(piece_index_t(num_pieces - 1));
			typed_bitfield<piece_index_t> const dense_peer(num_pieces, true);

			std::vector<piece_block> picked;
			results.emplace_back("piece picker: pick pieces, sparse peer", analyze([&] {
				pick(p, sparse_peer, 200, picked);
				do_not_optimize(picked);
			}));

			results.emplace_back("piece picker: pick pieces 64 times, dense peer", analyze([&] {
				for (int i = 0; i < 64; ++i)
				{
					pick(p, dense_peer, 4, picked);
					do_not_optimize(picked);
				}
			}));
		}

		// scenario 3: peers with every piece are tracked as a single m_seeds
		// counter, O(1) to add or remove. A peer that has all but one piece
		// fails that literal all-bits-set check and instead pays the full
		// per-piece bitfield scan from scenario 1 -- so a peer missing a single
		// piece out of num_pieces is far more expensive to account for than one
		// that's actually complete.
		{
			piece_picker p = make_picker();
			// each call is only a few instructions. Enough of them that the
			// handful of branch misses on loop entry and exit don't dominate
			results.emplace_back("piece picker: add/remove 1024 seeds", analyze([&] {
				for (int i = 0; i < 1024; ++i)
					p.inc_refcount_all(nullptr);
				for (int i = 0; i < 1024; ++i)
					p.dec_refcount_all(nullptr);
			}));

			typed_bitfield<piece_index_t> near_seed(num_pieces, true);
			near_seed.clear_bit(piece_index_t(0));
			results.emplace_back("piece picker: add/remove near-seed", analyze([&] {
				p.inc_refcount(near_seed, nullptr);
				p.dec_refcount(near_seed, nullptr);
			}));
		}

		// scenario 4: when a peer we've counted as a seed (via m_seeds) sends a
		// DONT_HAVE for one piece, the only way to represent "seed minus one
		// piece" is break_one_seed(), which converts the m_seeds count into real
		// per-piece peer_count increments across the whole piece map.
		{
			piece_picker p = make_picker();
			results.emplace_back("piece picker: break one seed", analyze([&] {
				p.inc_refcount_all(nullptr);
				// piece 0 has peer_count == 0 while a seed is present, so this
				// is what triggers break_one_seed()
				p.dec_refcount(piece_index_t(0), nullptr);
				// restore piece 0's count and drop the now-per-piece "seed"
				// back out, so the next iteration starts from the same state
				p.inc_refcount(piece_index_t(0), nullptr);
				p.dec_refcount_all(nullptr);
			}));
		}

		// scenario 5: m_pieces/m_priority_boundaries are rebuilt lazily -- any
		// bulk change just sets m_dirty, and the full rebuild is deferred to the
		// next pick. There's no incremental rebuild, so that next pick pays for
		// the whole piece list regardless of how small the change that dirtied
		// it was. Comparing a pick on an already-clean picker against a pick
		// immediately following a (cheap) dirtying change isolates that
		// deferred rebuild cost.
		{
			piece_picker p_clean = make_picker();
			p_clean.inc_refcount_all(nullptr);
			typed_bitfield<piece_index_t> const all_pieces(num_pieces, true);
			std::vector<piece_block> picked;
			pick(p_clean, all_pieces, 1, picked); // warm up: build m_pieces once

			results.emplace_back("piece picker: pick pieces 64 times, clean", analyze([&] {
				for (int i = 0; i < 64; ++i)
				{
					pick(p_clean, all_pieces, 1, picked);
					do_not_optimize(picked);
				}
			}));

			piece_picker p_dirty = make_picker();
			results.emplace_back("piece picker: pick pieces, after dirty", analyze([&] {
				// toggling a seed on/off dirties the picker cheaply (O(1));
				// the pick that follows is what pays for update_pieces()'s
				// O(n) rebuild
				p_dirty.inc_refcount_all(nullptr);
				pick(p_dirty, all_pieces, 1, picked);
				do_not_optimize(picked);
				p_dirty.dec_refcount_all(nullptr);
			}));
		}

		// scenario 6: m_downloads is a vector sorted by piece index. Looking up
		// a piece in it is a binary search, but inserting or removing a
		// downloading piece shifts every trailing element. With many pieces
		// open for download at once, inserting a low-index piece is far more
		// expensive than appending one near the end.
		{
			piece_picker p = make_picker();
			p.inc_refcount_all(nullptr);

			int const open_pieces = 5000;
			for (int i = 1; i <= open_pieces; ++i)
				p.mark_as_downloading(piece_block(piece_index_t(i), 0), nullptr);

			results.emplace_back("piece picker: mark as downloading, low index", analyze([&] {
				p.mark_as_downloading(piece_block(piece_index_t(0), 0), nullptr);
				p.abort_download(piece_block(piece_index_t(0), 0), nullptr);
			}));

			piece_block const high_block(piece_index_t(open_pieces + 1), 0);
			results.emplace_back(
				"piece picker: mark as downloading 32 times, high index", analyze([&] {
					for (int i = 0; i < 32; ++i)
					{
						p.mark_as_downloading(high_block, nullptr);
						p.abort_download(high_block, nullptr);
					}
				}));
		}

		// scenario 7: get_availability() and piece_priorities() copy one entry
		// per piece into the caller-provided vector unconditionally. Fine as an
		// occasional bulk query, but worth tracking for torrents with very
		// large piece counts.
		{
			piece_picker p = make_picker();
			p.inc_refcount_all(nullptr);

			// get_availability()/piece_priorities() resize() their out-param to
			// num_pieces on every call, so reusing these across samples avoids
			// a reallocation that isn't part of what's being measured
			lt::aux::vector<int, piece_index_t> avail;
			results.emplace_back("piece picker: get availability", analyze([&] {
				p.get_availability(avail);
				do_not_optimize(avail);
			}));

			std::vector<download_priority_t> prios;
			results.emplace_back("piece picker: piece priorities", analyze([&] {
				p.piece_priorities(prios);
				do_not_optimize(prios);
			}));
		}

		// scenario 8: prioritizing rare partial pieces orders every eligible
		// partial even when the request can be satisfied by just one or a few of
		// them. The availability levels repeat to resemble a swarm where many
		// pieces have the same rank, while still exercising both branches of the
		// partial-piece comparator.
		struct partial_case
		{
			int count;
			char const* one_block_name;
			char const* few_blocks_name;
			char const* all_blocks_name;
		};
		std::array<partial_case, 2> const partial_cases{{
			{100,
				"piece picker: rare partials, 100, 1 block",
				"piece picker: rare partials, 100, 16 blocks",
				nullptr},
			{5000,
				"piece picker: rare partials, 5000, 1 block",
				"piece picker: rare partials, 5000, 16 blocks",
				"piece picker: rare partials, 5000, all blocks"},
		}};
		for (auto const& c : partial_cases)
		{
			piece_picker p = make_picker();
			for (int i = 0; i < c.count; ++i)
			{
				piece_index_t const piece(i);
				for (int availability = 0; availability <= i % 8; ++availability)
					p.inc_refcount(piece, &peers[std::size_t(availability)]);
				p.mark_as_downloading(piece_block(piece, 0), nullptr);
			}

			typed_bitfield<piece_index_t> const all_pieces(num_pieces, true);
			std::vector<piece_block> picked;

			results.emplace_back(
				c.one_block_name, analyze([&] { pick_partials(p, all_pieces, 1, picked); }));
			results.emplace_back(
				c.few_blocks_name, analyze([&] { pick_partials(p, all_pieces, 16, picked); }));
			if (c.all_blocks_name != nullptr)
			{
				results.emplace_back(c.all_blocks_name,
					analyze([&] { pick_partials(p, all_pieces, c.count * 3, picked); }));
			}
		}

		// Exercise both sides of the heap/sort crossover with partials at
		// different completion levels. This catches thresholds based on nominal
		// piece capacity instead of the blocks that are actually selectable.
		struct partial_boundary_case
		{
			int free_blocks;
			char const* below_name;
			char const* at_name;
			char const* above_name;
		};
		std::array<partial_boundary_case, 3> const partial_boundary_cases{{
			{1,
				"piece picker: rare partial boundary, 1 free, below",
				"piece picker: rare partial boundary, 1 free, at",
				"piece picker: rare partial boundary, 1 free, above"},
			{2,
				"piece picker: rare partial boundary, 2 free, below",
				"piece picker: rare partial boundary, 2 free, at",
				"piece picker: rare partial boundary, 2 free, above"},
			{3,
				"piece picker: rare partial boundary, 3 free, below",
				"piece picker: rare partial boundary, 3 free, at",
				"piece picker: rare partial boundary, 3 free, above"},
		}};
		for (auto const& c : partial_boundary_cases)
		{
			constexpr int partial_count = 1000;
			piece_picker p = make_picker();
			for (int i = 0; i < partial_count; ++i)
			{
				piece_index_t const piece(i);
				for (int availability = 0; availability <= i % 8; ++availability)
					p.inc_refcount(piece, &peers[std::size_t(availability)]);
				for (int block = 0; block < 4 - c.free_blocks; ++block)
					p.mark_as_downloading(piece_block(piece, block), nullptr);
			}

			typed_bitfield<piece_index_t> const all_pieces(num_pieces, true);
			std::vector<piece_block> picked;
			int const boundary = partial_count * c.free_blocks / 10;
			results.emplace_back(
				c.below_name, analyze([&] { pick_partials(p, all_pieces, boundary - 1, picked); }));
			results.emplace_back(
				c.at_name, analyze([&] { pick_partials(p, all_pieces, boundary, picked); }));
			results.emplace_back(
				c.above_name, analyze([&] { pick_partials(p, all_pieces, boundary + 1, picked); }));
		}

		// scenario 9: pad blocks are never picked, so starting, picking and
		// cancelling a piece looks up its pad bytes. With pad files every piece
		// pays for that, not just the ones that have padding
		{
			piece_picker p = make_padded_picker();
			p.inc_refcount_all(nullptr);
			typed_bitfield<piece_index_t> const dense_peer(num_pieces, true);
			std::vector<piece_block> picked;
			results.emplace_back(
				"piece picker: pad files, pick pieces 64 times, dense peer", analyze([&] {
					for (int i = 0; i < 64; ++i)
					{
						pick(p, dense_peer, 4, picked);
						do_not_optimize(picked);
					}
				}));
		}
		{
			piece_picker p = make_padded_picker();
			p.inc_refcount_all(nullptr);

			int const open_pieces = 5000;
			for (int i = 1; i <= open_pieces; ++i)
				p.mark_as_downloading(piece_block(piece_index_t(i), 0), nullptr);

			piece_block const high_block(piece_index_t(open_pieces + 1), 0);
			results.emplace_back(
				"piece picker: pad files, mark as downloading 32 times, high index", analyze([&] {
					for (int i = 0; i < 32; ++i)
					{
						p.mark_as_downloading(high_block, nullptr);
						p.abort_download(high_block, nullptr);
					}
				}));
		}
		{
			int const count = 5000;
			piece_picker p = make_padded_picker();
			for (int i = 0; i < count; ++i)
			{
				piece_index_t const piece(i);
				for (int availability = 0; availability <= i % 8; ++availability)
					p.inc_refcount(piece, &peers[std::size_t(availability)]);
				p.mark_as_downloading(piece_block(piece, 0), nullptr);
			}

			typed_bitfield<piece_index_t> const all_pieces(num_pieces, true);
			std::vector<piece_block> picked;
			results.emplace_back("piece picker: pad files, rare partials, 5000, all blocks",
				analyze([&] { pick_partials(p, all_pieces, count * 3, picked); }));
		}
	}

} // namespace pp_bench

// peer_list benchmarks. m_peers is a deque sorted by address, so inserting
// or erasing a known entry shifts every trailing element and cost scales
// with list size. A minimal peer_connection_interface stand-in drives
// connection_closed() and set_connection() without pulling in the real
// peer_connection machinery.
namespace pl_bench {

using lt::make_address_v4;
using lt::aux::peer_list;
using lt::aux::torrent_peer;
using lt::aux::torrent_peer_allocator;
using lt::aux::torrent_state;

constexpr int num_peers = 3000; // matches settings_pack::max_peerlist_size's default

struct bench_peer_connection final : lt::peer_connection_interface
{
	explicit bench_peer_connection(lt::tcp::endpoint const& remote)
		: m_remote(remote)
	{}

#if TORRENT_USE_I2P
	lt::span<char const> destination() const override { return {}; }
	lt::sha256_hash destination_hash() const override { return {}; }
	lt::sha256_hash const& local_i2p_endpoint() const override
	{
		static lt::sha256_hash const empty;
		return empty;
	}
#endif
	lt::tcp::endpoint const& remote() const override { return m_remote; }
	lt::tcp::endpoint local_endpoint() const override { return {}; }
	void disconnect(lt::error_code const&, lt::operation_t, lt::disconnect_severity_t) override {}
	lt::peer_id const& pid() const override { return m_id; }
	lt::peer_id our_pid() const override { return m_id; }
	void set_holepunch_mode() override {}
	torrent_peer* peer_info_struct() const override { return m_tp; }
	void set_peer_info(torrent_peer* pi) override { m_tp = pi; }
	bool is_outgoing() const override { return true; }
	void add_stat(std::int64_t, std::int64_t) override {}
	bool fast_reconnect() const override { return true; }
	bool is_choked() const override { return false; }
	bool failed() const override { return false; }
	lt::aux::stat const& statistics() const override { return m_stat; }
	void get_peer_info(lt::peer_info&) const override {}
#ifndef TORRENT_DISABLE_LOGGING
	bool should_log(lt::peer_log_alert::direction_t) const override { return false; }
	void peer_log(lt::peer_log_alert::direction_t,
		lt::peer_log_alert::event_t,
		char const*,
		...) const noexcept override
	{}
#endif

	lt::tcp::endpoint m_remote;
	lt::peer_id m_id{};
	torrent_peer* m_tp = nullptr;
	lt::aux::stat m_stat;
};

// +1 so index 0 doesn't map to the unspecified (0.0.0.0) address, which
// add_peer() rejects
lt::tcp::endpoint addr(std::uint32_t const i)
{
	return lt::tcp::endpoint(make_address_v4(i + 1), 6881);
}

torrent_state make_state()
{
	torrent_state st;
	st.max_peerlist_size = 1'000'000; // large enough that add_peer() never evicts
	st.port = 6881;
	return st;
}

void run(std::vector<std::pair<char const*, measurement>>& results)
{
	static torrent_peer_allocator allocator;

	// scenario 1: add_peer() with no eviction pressure. The list is filled
	// with every odd address, leaving even addresses free; probe is one of
	// those free, mid-range addresses. Pairing add with erase keeps the
	// list size, and so the shift cost, steady across samples.
	{
		peer_list p(allocator);
		torrent_state st = make_state();
		for (int i = 0; i < num_peers; ++i)
			p.add_peer(addr(std::uint32_t(2 * i)), {}, {}, &st);
		st.erased.clear();

		lt::tcp::endpoint const probe = addr(std::uint32_t(num_peers + 1)); // even, mid-range
		results.emplace_back("peer_list: add peer", analyze([&] {
			torrent_peer* const tp = p.add_peer(probe, {}, {}, &st);
			do_not_optimize(tp);
			p.erase_peer(tp, &st);
			st.erased.clear();
		}));
	}

	// scenario 2: connection_closed() is O(1) on its own. set_connection()
	// reconnects the peer between samples so each call measures
	// connection_closed() against the same steady state, rather than
	// draining the list of connected peers.
	{
		peer_list p(allocator);
		torrent_state st = make_state();
		for (int i = 0; i < num_peers; ++i)
			p.add_peer(addr(std::uint32_t(i)), {}, {}, &st);
		st.erased.clear();

		torrent_peer* const tp = p.connect_one_peer(0, &st);
		st.erased.clear();
		bench_peer_connection c(tp->ip());
		c.set_peer_info(tp);
		p.set_connection(tp, &c);

		results.emplace_back("peer_list: disconnect peer 256 times", analyze([&] {
			for (int i = 0; i < 256; ++i)
			{
				p.connection_closed(c, 0, &st);
				p.set_connection(tp, &c);
			}
		}));
	}

	// scenario 3: evicting peers. erase_peers()'s weeding pass only runs
	// once the list is full, so adding one more peer to a full list
	// measures that pass plus the insert it makes room for. Every peer,
	// including the newly inserted one, is failcount-maxed so each
	// sample finds the list in the same, fully-evictable state.
	{
		peer_list p(allocator);
		torrent_state st = make_state();
		st.max_peerlist_size = num_peers;
		for (int i = 0; i < num_peers; ++i)
		{
			torrent_peer* const tp = p.add_peer(addr(std::uint32_t(i)), {}, {}, &st);
			p.set_failcount(tp, 3);
		}
		st.erased.clear();

		std::uint32_t next_addr = num_peers;
		auto const evict = [&] {
			torrent_peer* const tp = p.add_peer(addr(next_addr++), {}, {}, &st);
			do_not_optimize(tp);
			if (tp != nullptr)
				p.set_failcount(tp, 3);
			st.erased.clear();
		};
		results.emplace_back("peer_list: evict peers", analyze(evict, varying_cost_iterations));
	}
}

} // namespace pl_bench

// ip_filter benchmarks. access() resolves an address against a std::set of
// non-overlapping ranges (O(log n) in the number of ranges), so its cost
// depends on how many rules the filter holds rather than on where the
// looked-up address falls. A filter with many blocked ranges, alternating
// with allowed ranges across the whole address space, stands in for a
// moderately large user-supplied blocklist. IPv4 and IPv6 rules are kept in
// separate sets, so they are measured separately. IPv6 is also measured with
// all ranges inside a single /64, where the lower 64 bits decide every
// comparison.
namespace ipf_bench {

using lt::address;
using lt::address_v6;
using lt::ip_filter;
using lt::make_address_v4;

constexpr int num_blocked_ranges = 5000;

// the IPv4 address space, and the upper or lower 64 bits of the IPv6 address
// space, are split into 2 * num_blocked_ranges equal segments, alternating
// allowed and blocked, starting with an allowed segment
constexpr std::uint32_t segment4 =
	(std::numeric_limits<std::uint32_t>::max)() / (2 * num_blocked_ranges);
constexpr std::uint64_t segment6 =
	(std::numeric_limits<std::uint64_t>::max)() / (2 * num_blocked_ranges);

// the upper 64 bits of every address in the single /64 benchmarks
constexpr std::uint64_t prefix64 = 0x20010db800000000;

enum class family
{
	v4,
	v6,
	v6_in_64,
};

address_v6 make_address_v6(std::uint64_t const high, std::uint64_t const low)
{
	address_v6::bytes_type bytes;
	auto it = bytes.begin();
	lt::aux::write_uint64(high, it);
	lt::aux::write_uint64(low, it);
	return address_v6(bytes);
}

ip_filter make_filter()
{
	ip_filter f;
	for (std::uint32_t i = 0; i < num_blocked_ranges; ++i)
	{
		std::uint32_t const first4 = (2 * i + 1) * segment4;
		f.add_rule(
			make_address_v4(first4), make_address_v4(first4 + segment4 - 1), ip_filter::blocked);

		std::uint64_t const first6 = (2 * i + 1) * segment6;
		f.add_rule(make_address_v6(first6, 0),
			make_address_v6(first6 + segment6 - 1, (std::numeric_limits<std::uint64_t>::max)()),
			ip_filter::blocked);
	}
	return f;
}

ip_filter make_filter_in_64()
{
	ip_filter f;
	for (std::uint32_t i = 0; i < num_blocked_ranges; ++i)
	{
		std::uint64_t const first = (2 * i + 1) * segment6;
		f.add_rule(make_address_v6(prefix64, first),
			make_address_v6(prefix64, first + segment6 - 1),
			ip_filter::blocked);
	}
	return f;
}

constexpr std::uint32_t num_lookups = 1024;

// midpoints of segments spread evenly across the address space, so the
// lookups take different paths through the set
std::vector<address> lookup_addresses(family const fam, bool const blocked)
{
	std::vector<address> ret;
	ret.reserve(num_lookups);
	for (std::uint32_t i = 0; i < num_lookups; ++i)
	{
		std::uint32_t const range = i * num_blocked_ranges / num_lookups;
		std::uint32_t const seg = 2 * range + (blocked ? 1 : 0);
		switch (fam)
		{
			case family::v4:
				ret.emplace_back(make_address_v4(seg * segment4 + segment4 / 2));
				break;
			case family::v6:
				ret.emplace_back(
					make_address_v6(seg * segment6 + segment6 / 2, 0x0123456789abcdef));
				break;
			case family::v6_in_64:
				ret.emplace_back(make_address_v6(prefix64, seg * segment6 + segment6 / 2));
				break;
		}
	}
	return ret;
}

void run(std::vector<std::pair<char const*, measurement>>& results)
{
	ip_filter const spread = make_filter();
	ip_filter const in_64 = make_filter_in_64();

	struct ipf_case
	{
		char const* name;
		family fam;
		bool blocked;
	};
	std::array<ipf_case, 6> const cases{{
		{"ip_filter: 1024 IPv4 lookups, hit", family::v4, true},
		{"ip_filter: 1024 IPv4 lookups, miss", family::v4, false},
		{"ip_filter: 1024 IPv6 lookups, hit", family::v6, true},
		{"ip_filter: 1024 IPv6 lookups, miss", family::v6, false},
		{"ip_filter: 1024 IPv6 lookups in a /64, hit", family::v6_in_64, true},
		{"ip_filter: 1024 IPv6 lookups in a /64, miss", family::v6_in_64, false},
	}};
	for (auto const& c : cases)
	{
		ip_filter const& f = c.fam == family::v6_in_64 ? in_64 : spread;
		std::vector<address> const addrs = lookup_addresses(c.fam, c.blocked);
		std::uint32_t const expected = c.blocked ? ip_filter::blocked : 0;
		for (address const& a : addrs)
		{
			if (f.access(a) != expected)
				throw std::runtime_error(std::string(c.name) + ": unexpected access result");
		}
		results.emplace_back(c.name, analyze([&] {
			for (address const& a : addrs)
			{
				auto const ret = f.access(a);
				do_not_optimize(ret);
			}
		}));
	}
}

} // namespace ipf_bench

// merkle tree benchmarks: computing a root, building a proof, and
// validating a proof, over a tree whose leaf count is not a power of two.
namespace merkle_bench {

	using lt::sha256_hash;

	constexpr int num_leafs = 1000;

	std::vector<sha256_hash> make_leaves()
	{
		std::vector<sha256_hash> leaves(static_cast<std::size_t>(num_leafs));
		lt::hasher256 h;
		for (int i = 0; i < num_leafs; ++i)
		{
			h.reset();
			leaves[std::size_t(i)] = h.update(reinterpret_cast<char const*>(&i), sizeof(i)).final();
		}
		return leaves;
	}

	// full tree over `leaves`, padded to the next power of two with
	// all-zero hashes
	std::vector<sha256_hash> make_tree(std::vector<sha256_hash> const& leaves)
	{
		int const padded_leafs = lt::merkle_num_leafs(int(leaves.size()));
		std::vector<sha256_hash> tree(std::size_t(lt::merkle_num_nodes(padded_leafs)));
		int const first_leaf = lt::merkle_first_leaf(padded_leafs);
		std::copy(leaves.begin(), leaves.end(), tree.begin() + first_leaf);
		lt::merkle_fill_tree(tree, padded_leafs);
		return tree;
	}

	// uncle-hash chain from a leaf up to the root
	std::vector<sha256_hash> make_proof(std::vector<sha256_hash> const& tree, int leaf_idx)
	{
		std::vector<sha256_hash> proof;
		for (int cursor = leaf_idx; cursor != 0; cursor = lt::merkle_get_parent(cursor))
			proof.push_back(tree[std::size_t(lt::merkle_get_sibling(cursor))]);
		return proof;
	}

	// nodes a proof validation for `leaf_idx` can write to, so they can be
	// reset between benchmark samples without clearing the whole tree
	std::vector<int> touched_nodes(int leaf_idx)
	{
		std::vector<int> nodes;
		for (int cursor = leaf_idx; cursor != 0; cursor = lt::merkle_get_parent(cursor))
		{
			nodes.push_back(cursor);
			nodes.push_back(lt::merkle_get_sibling(cursor));
		}
		return nodes;
	}

	void run(std::vector<std::pair<char const*, measurement>>& results)
	{
		std::vector<sha256_hash> const leaves = make_leaves();
		std::vector<sha256_hash> const tree = make_tree(leaves);
		int const padded_leafs = lt::merkle_num_leafs(int(leaves.size()));

		std::vector<sha256_hash> scratch;
		lt::hasher256 h;
		results.emplace_back("merkle: compute root", analyze([&] {
			auto const root =
				lt::merkle_root_scratch(leaves, padded_leafs, sha256_hash{}, scratch, h);
			do_not_optimize(root);
		}));

		int const leaf_idx = lt::merkle_first_leaf(padded_leafs);
		results.emplace_back("merkle: create proof 64 times", analyze([&] {
			// the uncle hashes go to a sink rather than a vector, so the
			// allocator doesn't dominate the cost
			for (int i = 0; i < 64; ++i)
			{
				for (int cursor = leaf_idx; cursor != 0; cursor = lt::merkle_get_parent(cursor))
				{
					sha256_hash const sink = tree[std::size_t(lt::merkle_get_sibling(cursor))];
					do_not_optimize(sink);
				}
			}
		}));

		std::vector<sha256_hash> const proof = make_proof(tree, leaf_idx);
		sha256_hash const leaf_hash = tree[std::size_t(leaf_idx)];
		std::vector<int> const touched = touched_nodes(leaf_idx);
		std::vector<sha256_hash> target_tree(tree.size());
		target_tree[0] = tree[0];
		results.emplace_back("merkle: validate proof", analyze([&] {
			for (int const idx : touched)
				target_tree[std::size_t(idx)].clear();
			auto const ok =
				lt::merkle_validate_and_insert_proofs(target_tree, leaf_idx, leaf_hash, proof);
			do_not_optimize(ok);
		}));
	}

} // namespace merkle_bench

// tracker_list benchmarks, over a torrent with a large tracker list. The
// operations that run on every tracker response or announce must not scale
// with the number of trackers more than necessary, since a full announce
// round makes one request per tracker.
namespace tl_bench {

using lt::aux::announce_flags_t;
using lt::aux::announce_slot;
using lt::aux::tracker_list;
namespace announce_flags = lt::aux::announce_flags;
using namespace std::chrono_literals;

constexpr int num_trackers = 300;

lt::time_point32 const now(1000000s);

std::vector<lt::announce_entry> make_entries(int const count, int const num_tiers)
{
	std::vector<lt::announce_entry> ret;
	ret.reserve(std::size_t(count));
	for (int i = 0; i < count; ++i)
	{
		std::array<char, 80> url;
		std::snprintf(url.data(), url.size(), "http://tracker%d.example.com:6969/announce", i);
		ret.emplace_back(url.data());
		ret.back().tier = std::uint8_t(i % num_tiers);
	}
	return ret;
}

void populate(tracker_list& tl, std::vector<lt::announce_entry> const& entries)
{
	tl.replace(entries);
	std::vector<lt::aux::listen_socket_handle> const sockets(1);
	tl.refresh_endpoints(1, sockets, false);
}

// no slot is due, so a dry run sends nothing. Failing slots don't count as
// working, so selection doesn't stop at the first one
void set_state(tracker_list& tl, int const fails)
{
	for (auto& ae : tl)
	{
		for (auto& aep : ae.endpoints)
		{
			for (auto& a : aep.info_hashes)
			{
				a.fails = std::uint8_t(fails);
				a.next_announce = now + 30min;
				a.min_announce = now + 1min;
			}
		}
	}
}

// the dry run that re-arms the tracker timer
lt::time_point32 dry_run(tracker_list& tl, announce_flags_t const flags)
{
	return tl.select_announces(
		now,
		flags | announce_flags::v1,
		[](lt::aux::announce_entry const&) { return true; },
		[](announce_slot const&) {});
}

lt::aux::announce_infohash& first_slot(lt::aux::announce_entry& ae)
{
	return ae.endpoints.front().info_hashes[lt::protocol_version::V1];
}

void run(std::vector<std::pair<char const*, measurement>>& results)
{
	std::vector<lt::announce_entry> const one_tier = make_entries(num_trackers, 1);
	std::vector<lt::announce_entry> const many_tiers = make_entries(num_trackers, 30);

	{
		tracker_list tl;
		populate(tl, one_tier);
		std::vector<std::string> urls;
		for (auto const& ae : tl)
		{
			if (urls.size() == 100)
				break;
			urls.push_back(ae.url);
		}
		results.emplace_back("tracker_list: find_tracker, 100 lookups", analyze([&] {
			for (std::string const& u : urls)
			{
				auto const* ae = tl.find_tracker(u);
				do_not_optimize(ae);
			}
		}));
	}

	struct select_case
	{
		char const* name;
		std::vector<lt::announce_entry> const& entries;
		int fails;
		announce_flags_t flags;
		int calls;
	};
	std::array<select_case, 3> const select_cases{{
		// the common case, selection stops at the first working tracker
		{"tracker_list: select_announces, 300 trackers, first working, 100 calls",
			one_tier,
			0,
			{},
			100},
		// no working tracker, every tier is walked
		{"tracker_list: select_announces, 300 trackers in 30 tiers, all failing",
			many_tiers,
			1,
			{},
			1},
		{"tracker_list: select_announces, 300 trackers in 30 tiers, all tiers and trackers",
			many_tiers,
			0,
			announce_flags::all_tiers | announce_flags::all_trackers,
			1},
	}};
	for (auto const& c : select_cases)
	{
		tracker_list tl;
		populate(tl, c.entries);
		set_state(tl, c.fails);
		if (dry_run(tl, c.flags) != now + 30min)
			throw std::runtime_error(std::string(c.name) + ": unexpected deadline");
		results.emplace_back(c.name, analyze([&] {
			for (int i = 0; i < c.calls; ++i)
			{
				auto const deadline = dry_run(tl, c.flags);
				do_not_optimize(deadline);
			}
		}));
	}

	{
		tracker_list tl;
		populate(tl, one_tier);
		tl.set_scrape(
			first_slot(*tl.begin()), {.complete = 1000, .incomplete = 1000, .downloaded = 1000});
		std::vector<lt::aux::announce_infohash*> slots;
		for (auto& ae : tl)
			slots.push_back(&first_slot(ae));
		// responses from trackers that don't hold the maximum
		results.emplace_back("tracker_list: set_scrape, 299 updates below max", analyze([&] {
			for (int i = 1; i < num_trackers; ++i)
			{
				tl.set_scrape(*slots[std::size_t(i)],
					{.complete = i % 100, .incomplete = i % 50, .downloaded = i});
			}
			do_not_optimize(tl.scrape_max());
		}));

		// the tracker holding the maximum reports a lower value, which
		// requires a rescan
		results.emplace_back("tracker_list: set_scrape, max holder drops", analyze([&] {
			tl.set_scrape(*slots[0], {.complete = 2000, .incomplete = 2000, .downloaded = 2000});
			tl.set_scrape(*slots[0], {.complete = 1000, .incomplete = 1000, .downloaded = 1000});
			do_not_optimize(tl.scrape_max());
		}));
	}

	{
		tracker_list tl;
		populate(tl, one_tier);
		results.emplace_back(
			"tracker_list: deprioritize_tracker, 300 trackers in a tier, 20 calls", analyze([&] {
				for (int i = 0; i < 20; ++i)
					tl.deprioritize_tracker(&*tl.begin());
				do_not_optimize(tl.size());
			}));
	}
}

} // namespace tl_bench

using benchmark_results = std::vector<std::pair<char const*, measurement>>;

#if !defined TORRENT_DISABLE_ENCRYPTION
namespace crypto_bench {

void run(benchmark_results& results)
{
	using namespace lt::aux;

	// key generation: random secret + (2 ^ secret) % prime
	results.emplace_back(
		"dh_key_exchange", analyze([] { dh_key_exchange const dh; }, varying_cost_iterations));

	// a peer's public key to react to, exported the same way it would
	// arrive off the wire
	dh_key_exchange const peer;
	auto const& peer_key = peer.get_local_key();

	// shared secret: (peer_pubkey ^ secret) % prime. this modexp is the
	// operation that dominates the per-connection DH cost, isolated here
	// from key generation and from hashing the resulting secret
	dh_key_exchange dh;
	results.emplace_back("dh_compute_secret", analyze([&] {
		dh.compute_secret(reinterpret_cast<std::uint8_t const*>(peer_key.data()));
	}));

	// the total DH cost incurred by one side of a PE handshake: generate
	// a local key pair, then compute the shared secret from the peer's
	// key
	auto const handshake = [&] {
		dh_key_exchange local;
		local.compute_secret(reinterpret_cast<std::uint8_t const*>(peer_key.data()));
	};
	results.emplace_back("dh_handshake", analyze(handshake, varying_cost_iterations));

	// RC4 stream cipher throughput, encrypting a single 16 kiB buffer (the
	// size of one block, the unit of transfer in the BitTorrent protocol).
	// decrypt() runs the same underlying rc4_encrypt() core over the same
	// amount of data, just against the peer key schedule, so its cost
	// tracks this benchmark and isn't measured separately.
	lt::sha1_hash const rc4_key = lt::hasher("bencher-rc4-key", 15).final();

	rc4_handler rc4_enc;
	rc4_enc.set_outgoing_key(rc4_key);
	std::vector<char> rc4_buf(16 * 1024);
	results.emplace_back("rc4_encrypt", analyze([&] {
		lt::span<char> iovec(rc4_buf);
		auto const ret = rc4_enc.encrypt(iovec);
		do_not_optimize(ret);
	}));
}

} // namespace crypto_bench
#endif

void run_load_torrent(benchmark_results& results, char const* filename)
{
	std::vector<char> const buf = read_file(fs::path("bench-torrents") / filename);
	measurement const s = analyze([&] {
		auto const atp = lt::load_torrent_buffer(buf);
		do_not_optimize(atp);
	});
	results.emplace_back(filename, s);
}

// without an argument, prints the number of benchmark groups. With one, runs
// the group with that index. run_bencher.py runs every group in a process of
// its own, so its heap layout doesn't depend on what the other groups
// allocated and freed
int main(int argc, char const* argv[])
try
{
	std::vector<std::function<void(benchmark_results&)>> groups;
#if !defined TORRENT_DISABLE_ENCRYPTION
	groups.emplace_back(&crypto_bench::run);
#endif
	for (char const* filename : benchmark_cases)
		groups.emplace_back([filename](benchmark_results& r) { run_load_torrent(r, filename); });
	groups.emplace_back(&pp_bench::run);
	groups.emplace_back(&pl_bench::run);
	groups.emplace_back(&ipf_bench::run);
	groups.emplace_back(&merkle_bench::run);
	groups.emplace_back(&tl_bench::run);

	if (argc < 2)
	{
		std::cout << groups.size() << "\n";
		return 0;
	}

	if (!RUNNING_ON_VALGRIND)
		throw std::runtime_error("must be run under callgrind, see run_bencher.py");

	int const group = std::atoi(argv[1]);
	if (group < 0 || group >= int(groups.size()))
		throw std::runtime_error("no such benchmark group: " + std::string(argv[1]));

	reseed_rng();
	benchmark_results results;
	groups[std::size_t(group)](results);
	print_manifest(results);
}
catch (std::exception const& e)
{
	std::cerr << "ERROR: " << e.what() << "\n";
	return 1;
}
