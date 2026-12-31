/*

Copyright (c) 2024, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <algorithm>
#include <iostream>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstring> // for std::memcmp
#include <memory>
#include <string> // for std::to_string
#include <vector>
#include "test.hpp"
#include "disk_io_test.hpp"
#include "setup_transfer.hpp"
#include "test_utils.hpp"
#include "libtorrent/disk_interface.hpp"
#include "libtorrent/disk_observer.hpp"
#include "libtorrent/session_params.hpp" // for disk_io_constructor_type
#include "libtorrent/settings_pack.hpp" // for default_settings
#include "libtorrent/flags.hpp"
#include "libtorrent/storage_defs.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/pread_disk_job.hpp"
#include "libtorrent/aux_/pread_storage.hpp"
#include "libtorrent/aux_/file_pool.hpp"
#include "libtorrent/aux_/storage_utils.hpp"
#include "libtorrent/aux_/path.hpp" // for create_directories, combine_path

using namespace std::chrono_literals;
using namespace std::string_literals;

using disk_test_mode_t = lt::flags::bitfield_flag<std::uint32_t, struct disk_test_mode_tag>;

namespace test_mode {
	using lt::operator ""_bit;
constexpr disk_test_mode_t v1 = 0_bit;
constexpr disk_test_mode_t v2 = 1_bit;
}

namespace {

struct counting_disk_observer final : lt::disk_observer
{
	void on_disk() override { ++calls; }
	int calls = 0;
};

}

// Create a storage for the already-populated `fs` on `disk`. `fs` must outlive
// the returned handle (the storage keeps a reference to it); renamed_files and
// priorities are copied into the storage, so the helper can own them.
static lt::storage_holder add_test_torrent(lt::disk_interface& disk,
	lt::file_storage const& fs,
	char const* const save_path,
	bool const v1,
	bool const v2)
{
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::renamed_files rf;
	lt::storage_params const params{
		fs,
		rf,
		save_path,
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		v1,
		v2,
	};
	return disk.new_torrent(params, std::shared_ptr<void>());
}

#ifdef TORRENT_SIMULATE_SLOW_WRITE
// a storage must be stopped before it's removed, to wait for any opportunistic
// hashing of its pieces to finish
static void stop_test_torrent(
	lt::disk_interface& disk, lt::io_context& ios, lt::storage_holder const& storage)
{
	bool stopped = false;
	disk.async_stop_torrent(storage, [&] {
		stopped = true;
		ios.stop();
	});
	disk.submit_jobs();
	ios.restart();
	ios.run_for(10s);
	ios.restart();
	TEST_CHECK(stopped);
}
#endif

static void disk_io_test_suite_impl(lt::disk_io_constructor_type disk_io,
	disk_test_mode_t const flags,
	int const piece_size,
	int const num_files,
	int const hasher_threads,
	int const disk_threads,
	bool const raise_fence,
	bool const stacked_fence,
	lt::settings_pack sett)
{
	lt::io_context ios;
	lt::counters cnt;
	sett.set_int(lt::settings_pack::hashing_threads, hasher_threads);
	sett.set_int(lt::settings_pack::aio_threads, disk_threads);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	std::cout << "disk_io_test_suite: "
		<< ((flags & test_mode::v1) ? "v1 " : "")
		<< ((flags & test_mode::v2) ? "v2 " : "")
		<< " disk-threads: " << disk_threads
		<< " hasher_threads: " << hasher_threads
		<< " num-files: " << num_files
		<< " piece_size: " << piece_size
		<< std::endl;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	std::int64_t total_size = 0;
	for (int i = 0; i < num_files; ++i)
	{
		int const file_size = piece_size * 2 + i * 11;
		total_size += file_size;
		fs.add_file("test-torrent/file-" + std::to_string(i), file_size, {});
	}
	fs.set_num_pieces(int((total_size + piece_size - 1) / piece_size));

	lt::storage_holder storage = add_test_torrent(*disk_thread,
		fs,
		"test_torrent_store",
		bool(flags & test_mode::v1),
		bool(flags & test_mode::v2));

	int blocks_written = 0;
	int expect_written = 0;
	int hashes_done = 0;
	int expect_hashes = 0;
	int clears_done = 0;
	int expect_clears = 0;
	bool const need_v1 = bool(flags & test_mode::v1);
	bool const need_v2 = bool(flags & test_mode::v2);
	int const block_size = std::min(lt::default_block_size, piece_size);
	for (lt::piece_index_t p : fs.piece_range())
	{
		int const len = need_v1 ? fs.piece_size(p) : fs.piece_size2(p);
		std::vector<char> const buffer = generate_piece(p, len);

		// Raise a per-storage fence right before this piece's writes. Clearing
		// p while it is still empty is a no-op clear, but it raises the fence,
		// so the writes (and the hash) below are queued behind it and only
		// inserted/run when the clear lowers it. If the fence machinery ran the
		// hash before the queued writes landed in the cache, the hash would not
		// match. We deliberately don't submit_jobs() until the whole piece is
		// queued, so the fence stays up across all of p's writes.
		if (raise_fence || stacked_fence)
		{
			disk_thread->async_clear_piece(
				storage, p, [&clears_done](lt::piece_index_t) { ++clears_done; });
			++expect_clears;
		}
		for (int block = 0; block < len; block += block_size)
		{
			int const write_size = std::min(block_size, len - block);
			bool const last_block = (block + block_size >= len);
			lt::disk_job_flags_t const disk_flags = last_block
				? lt::disk_interface::flush_piece
				: lt::disk_job_flags_t{};
			disk_thread->async_write(storage
				, lt::peer_request{p, block, write_size}
				, buffer.data() + block
				, std::shared_ptr<lt::disk_observer>()
				, [&](lt::storage_error const& e) {
					if (e.ec) {
						std::cout << "ERROR: failed to write block (p: " << p
							<< " b: " << block
							<< " s: " << write_size
							<< "): (" << e.ec.value()
							<< ") " << e.ec.message() << std::endl;
							std::abort();
					}
					++blocks_written;
				}
				, disk_flags);
			++expect_written;

			// stacked-fence regression: right after this piece's first block,
			// raise a SECOND fence (a no-op clear on the next, still-empty piece)
			// before the rest of the piece is written. While both fences are up,
			// lowering the first reposts this partial piece's first block into the
			// cache ahead of the second (still-raised) fence. Nothing would flush
			// that partial piece, so before the fix the second fence waited on it
			// forever; the re-armed fence flush keeps it moving.
			if (stacked_fence && block == 0 && !last_block
				&& static_cast<int>(p) + 1 < fs.num_pieces())
			{
				lt::piece_index_t const next{static_cast<int>(p) + 1};
				disk_thread->async_clear_piece(
					storage, next, [&clears_done](lt::piece_index_t) { ++clears_done; });
				++expect_clears;
			}

			if (last_block)
			{
				// Issuing async_hash after a full piece is written ensures the
				// disk cache flushes the blocks (flush only happens once hashing
				// completes).
				int const blocks_in_piece = (len + block_size - 1) / block_size;
				auto v2_hashes = need_v2
					? std::make_shared<std::vector<lt::sha256_hash>>(std::size_t(blocks_in_piece))
					: std::make_shared<std::vector<lt::sha256_hash>>();
				lt::disk_job_flags_t const hash_flags = need_v1
					? lt::disk_interface::v1_hash
					: lt::disk_job_flags_t{};
				// expected hashes computed from the same generate_piece data.
				// v2 pieces don't span file boundaries, so v2 hashes only cover
				// the v2 portion (up to piece_size2) of the block buffer.
				std::vector<lt::sha256_hash> expected_v2;
				lt::sha1_hash expected_v1;
				if (need_v2)
				{
					expected_v2.resize(std::size_t(blocks_in_piece));
					int const v2_blocks = fs.blocks_in_piece2(p);
					int const v2_size = fs.piece_size2(p);
					for (int b = 0; b < v2_blocks; ++b)
					{
						int const off = b * block_size;
						int const bsize = std::min(block_size, v2_size - off);
						lt::hasher256 hh;
						hh.update({buffer.data() + off, bsize});
						expected_v2[std::size_t(b)] = hh.final();
					}
				}
				if (need_v1)
				{
					lt::hasher hh;
					hh.update({buffer.data(), len});
					expected_v1 = hh.final();
				}

				disk_thread->async_hash(storage,
					p,
					lt::span<lt::sha256_hash>(*v2_hashes),
					hash_flags | lt::disk_interface::flush_piece,
					[&hashes_done,
						p,
						v2_hashes,
						need_v1,
						need_v2,
						hash_expected_v2 = std::move(expected_v2),
						expected_v1](lt::piece_index_t,
						lt::sha1_hash const& v1_hash,
						lt::storage_error const& e) {
						if (e.ec)
						{
							std::cout << "ERROR: failed to hash piece (p: " << p
								<< "): (" << e.ec.value()
								<< ") " << e.ec.message() << std::endl;
							std::abort();
						}
						if (need_v2)
						{
							TEST_EQUAL(v2_hashes->size(), hash_expected_v2.size());
							for (std::size_t i = 0; i < hash_expected_v2.size(); ++i)
								TEST_CHECK((*v2_hashes)[i] == hash_expected_v2[i]);
						}
						if (need_v1)
							TEST_CHECK(v1_hash == expected_v1);
						++hashes_done;
					});
				++expect_hashes;
			}

			disk_thread->submit_jobs();
		}
	}

	auto const start_time = lt::aux::time_now();
#ifdef TORRENT_SIMULATE_SLOW_HASH
	auto const timeout = lt::seconds(30);
#else
	auto const timeout = lt::seconds(20);
#endif
	while (blocks_written < expect_written || hashes_done < expect_hashes
		|| clears_done < expect_clears)
	{
		// each disk/hasher worker thread holds an executor_work_guard on `ios`
		// for its entire lifetime (see disk_io_thread_pool.cpp), so run_for()
		// can never observe "no more work" and always blocks for the full
		// requested duration -- regardless of how quickly the job completes.
		// Poll with a short slice so completion is noticed promptly instead
		// of paying a flat per-wait tax.
		ios.run_for(5ms);
		std::cout << "blocks_written: " << blocks_written << "/" << expect_written
				  << " hashes_done: " << hashes_done << "/" << expect_hashes
				  << " clears_done: " << clears_done << "/" << expect_clears << std::endl;

		if (lt::aux::time_now() - start_time > timeout)
		{
			TEST_ERROR("timeout");
			break;
		}
	}

	TEST_EQUAL(blocks_written, expect_written);
	TEST_EQUAL(hashes_done, expect_hashes);
	TEST_EQUAL(clears_done, expect_clears);
}

static void disk_io_test_suite(lt::disk_io_constructor_type disk_io,
	int const num_files,
	bool const raise_fence = false,
	bool const stacked_fence = false,
	lt::settings_pack const& sett = lt::default_settings())
{
	// posix_disk_io is single-threaded; disk_threads has no effect, so don't
	// re-run the same configuration twice.
	bool const single_threaded = is_single_threaded_disk_io(disk_io);
	for (disk_test_mode_t flags : {test_mode::v1, test_mode::v2, test_mode::v1 | test_mode::v2})
	{
		for (int hasher_threads : {0, 2})
		{
			for (int disk_threads : {0, 2})
			{
				if (single_threaded && disk_threads != 0) continue;
				for (int piece_size : {300, 0x8000})
				{
					disk_io_test_suite_impl(disk_io,
						flags,
						piece_size,
						num_files,
						hasher_threads,
						disk_threads,
						raise_fence,
						stacked_fence,
						sett);
				}
			}
		}
	}
}

// Verify that async_hash2 returns the correct SHA-256 for a block that has
// been written but is still sitting in the disk cache (for pread_disk_io) /
// store buffer (for mmap_disk_io). With aio_threads=0 there is no thread to
// flush the cache to disk. In this state any hash2 implementation that falls
// through to a disk read would read zeros (the block has not been written to
// disk yet) and produce a wrong hash. With `pad`, file-0 is followed by a pad
// file, so in a hybrid torrent the block at its end is written with more bytes
// than its v2 hash covers.
static void hash2_before_flush_impl(lt::disk_io_constructor_type disk_io,
	disk_test_mode_t const flags,
	int const piece_size,
	bool const pad)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::aio_threads, 0);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	std::cout << "hash2_before_flush: " << ((flags & test_mode::v1) ? "v1 " : "")
			  << ((flags & test_mode::v2) ? "v2 " : "") << " piece_size: " << piece_size
			  << (pad ? " pad" : "") << std::endl;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	int const file_size = piece_size * 3 + 17;
	fs.add_file("hash2_before_flush_torrent/file-0", file_size, {});
	if (pad)
	{
		int const pad_size = piece_size - 17;
		fs.add_file("hash2_before_flush_torrent/.pad/" + std::to_string(pad_size),
			pad_size,
			lt::file_storage::flag_pad_file);
		fs.add_file("hash2_before_flush_torrent/file-1", piece_size, {});
	}
	fs.set_num_pieces(int((fs.total_size() + piece_size - 1) / piece_size));

	lt::storage_holder storage = add_test_torrent(*disk_thread,
		fs,
		"hash2_before_flush_store",
		bool(flags & test_mode::v1),
		bool(flags & test_mode::v2));

	int const block_size = std::min(lt::default_block_size, piece_size);
	bool const need_v1 = bool(flags & test_mode::v1);

	// only counts hash2 callbacks: write callbacks won't fire here because
	// nothing flushes the cache to disk.
	int hashes_done = 0;
	int hashes_expected = 0;
	bool any_mismatch = false;

	for (lt::piece_index_t p : fs.piece_range())
	{
		int const piece_size_v2 = fs.piece_size2(p);
		int const len = need_v1 ? fs.piece_size(p) : piece_size_v2;
		auto buffer = std::make_shared<std::vector<char>>(generate_piece(p, len));
		for (int off = 0; off < len; off += block_size)
		{
			int const write_size = std::min(block_size, len - off);
			disk_thread->async_write(
				storage,
				lt::peer_request{p, off, write_size},
				buffer->data() + off,
				std::shared_ptr<lt::disk_observer>(),
				[buffer](lt::storage_error const&) {
					// hold the buffer alive while a write is outstanding;
					// no other action needed
				},
				lt::disk_job_flags_t{});

			// only verify blocks inside the v2 piece (v2 pieces don't cross
			// file boundaries, so v1 padding past piece_size2 is not covered).
			if (off >= piece_size_v2) continue;

			int const v2_size = std::min(block_size, piece_size_v2 - off);
			lt::hasher256 hh;
			hh.update({buffer->data() + off, v2_size});
			lt::sha256_hash const expected = hh.final();

			// pread_disk_io hashes v2 blocks as they are written, and the first
			// async_hash2() of a block takes that hash. The second call misses
			// it and hashes the block from the cache.
			for (int i = 0; i < 2; ++i)
			{
				disk_thread->async_hash2(storage,
					p,
					off,
					lt::disk_job_flags_t{},
					[&hashes_done, &any_mismatch, expected, p, off](lt::piece_index_t,
						lt::sha256_hash const& hash,
						lt::storage_error const& e) {
						if (e.ec)
						{
							std::cout << "ERROR: failed to hash2 (p: " << p << " off: " << off
									  << "): (" << e.ec.value() << ") " << e.ec.message()
									  << std::endl;
							std::abort();
						}
						if (hash != expected)
						{
							std::cout << "MISMATCH at piece " << p << " offset " << off
									  << ": expected " << expected << " got " << hash << std::endl;
							any_mismatch = true;
						}
						++hashes_done;
					});
				++hashes_expected;
			}

			disk_thread->submit_jobs();
		}
	}

	// also drain any cached blocks so the disk_io destructor's m_cache.size()
	// == 0 assert is happy. clear_piece aborts the queued write jobs (their
	// callbacks fire with cancel) and drops the cached buffers. The hash2
	// results were computed inline above, so issuing the clears now does not
	// affect the values the hash2 callbacks will deliver.
	int cleared = 0;
	int const num_pieces = static_cast<int>(fs.num_pieces());
	for (lt::piece_index_t p : fs.piece_range())
	{
		disk_thread->async_clear_piece(storage, p, [&cleared](lt::piece_index_t) { ++cleared; });
	}
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	auto const timeout = lt::seconds(20);
	while (hashes_done < hashes_expected || cleared < num_pieces)
	{
		// see disk_io_test_suite_impl for why this polls with a short slice
		// instead of run_for(1s): a live worker thread's executor_work_guard
		// stops run_for() from ever returning early.
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > timeout)
		{
			TEST_ERROR("timeout");
			break;
		}
	}

	TEST_EQUAL(hashes_done, hashes_expected);
	TEST_EQUAL(cleared, num_pieces);
	TEST_CHECK(!any_mismatch);
}

static void hash2_before_flush_suite(lt::disk_io_constructor_type disk_io)
{
	for (disk_test_mode_t flags : {test_mode::v2, test_mode::v1 | test_mode::v2})
	{
		for (int piece_size : {0x4000, 0x8000})
		{
			for (bool const pad : {false, true})
				hash2_before_flush_impl(disk_io, flags, piece_size, pad);
		}
	}
}

enum class read_case
{
	cache_miss, // neither block cached; the read is served from disk
	cache_hit, // both blocks cached; the read is served from the cache
	partial, // block 0 cached, block 1 on disk; served as a partial_read
	partial_fence // block 0 cached, block 1 queued behind a fence
};

// Exercises unaligned reads that cross a block boundary in pread_disk_io, in
// four cache states (read_case). The disk is seeded (phase 1) with bytes that
// differ from the cache content (phase 2, bit-inverted), so a read returns the
// expected bytes only when served from the intended place. Each block of the
// crossing read is verified against its own source (cache or disk), so the
// partial cases check the two halves are stitched together correctly.
//
// partial is the case prepare_read() turns into a partial_read: block 0 is in the
// cache and block 1 is only on disk, so the cached half is copied and the missing
// half is read from disk.
//
// partial_fence adds a storage fence: block 0 is cached and block 1 is a write
// queued behind the fence. The read is posted while the fence is up, so it is
// parked behind block 1's write. When the fence lowers, block 1's write is
// reposted into the cache ahead of the read, and prepare_read() (re-run on the
// unblocked read) must reflect it -- this is the ordering invariant a read
// resumed from a fence must observe writes resumed ahead of it.
static void unaligned_cross_block_read_impl(
	lt::disk_io_constructor_type disk_io, int const piece_size, read_case const rc)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::aio_threads, 2);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const block_size = std::min(lt::default_block_size, piece_size);
	TEST_CHECK(piece_size >= 2 * block_size);

	std::cout << "unaligned_cross_block_read: piece_size: " << piece_size << " case: " << int(rc)
			  << std::endl;

	int const num_test_pieces = 8;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	// one extra, never-written piece to raise a no-op storage fence on.
	int const file_size = piece_size * (num_test_pieces + 1);
	fs.add_file("unaligned_read_torrent/file-0", file_size, {});
	fs.set_num_pieces(int((file_size + piece_size - 1) / piece_size));

	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "unaligned_read_store", true /*v1*/, false /*v2*/);

	lt::piece_index_t const fence_piece{num_test_pieces};

	auto const drive = [&ios](auto cond, char const* what) {
		auto const start = lt::aux::time_now();
		while (cond())
		{
			// see disk_io_test_suite_impl for why this polls with a short
			// slice instead of run_for(1s): a live worker thread's
			// executor_work_guard stops run_for() from ever returning early.
			ios.run_for(5ms);
			if (lt::aux::time_now() - start > 20s)
			{
				TEST_ERROR(what);
				break;
			}
		}
	};

	// phase 1: write each test piece fully and flush it to disk, so the disk
	// holds the correct bytes as a fallback.
	int hashes_done = 0;
	int hashes_expected = 0;
	int p1_writes_done = 0;
	int p1_writes_expected = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		int const len = fs.piece_size(p);
		// async_write copies the buffer synchronously, so a local outlives the call.
		std::vector<char> const buffer = generate_piece(p, len);
		for (int off = 0; off < len; off += block_size)
		{
			int const ws = std::min(block_size, len - off);
			disk_thread->async_write(
				storage,
				lt::peer_request{p, off, ws},
				buffer.data() + off,
				std::shared_ptr<lt::disk_observer>(),
				[&p1_writes_done](lt::storage_error const& e) {
					TEST_CHECK(!e.ec);
					++p1_writes_done;
				},
				lt::disk_job_flags_t{});
			++p1_writes_expected;
		}
		disk_thread->async_hash(storage,
			p,
			lt::span<lt::sha256_hash>{},
			lt::disk_interface::v1_hash | lt::disk_interface::flush_piece,
			[&hashes_done](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const& e) {
				TEST_CHECK(!e.ec);
				++hashes_done;
			});
		++hashes_expected;
		disk_thread->submit_jobs();
	}
	drive([&] { return hashes_done < hashes_expected; }, "timeout (phase 1)");
	// wait until every phase-1 block is on disk (write callback fires after pwrite).
	drive([&] { return p1_writes_done < p1_writes_expected; }, "timeout (phase 1 writes)");
	// clear phase-1 cache entries before phase 2 writes to the same pieces.
	// with hashing_threads=0, async_hash's fast path sets piece_hash_returned_flag
	// without flushing; the flag stays in the cache until the generic thread evicts
	// the entry, which may not happen before phase 2's insert() hits the assert.
	int p1_clears_done = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		disk_thread->async_clear_piece(
			storage, p, [&p1_clears_done](lt::piece_index_t) { ++p1_clears_done; });
	}
	disk_thread->submit_jobs();
	drive([&] { return p1_clears_done < num_test_pieces; }, "timeout (inter-phase drain)");

	// phase 2: put each piece's cache into the state under test, then issue an
	// unaligned read crossing the block 0/block 1 boundary and verify the bytes.
	// For partial_fence, whether an iteration actually parks the read behind the
	// fence is timing dependent, so iterate several pieces to reliably hit the
	// path.
	int reads_done = 0;
	int reads_expected = 0;
	int clears_done = 0;
	int clears_expected = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		int const len = fs.piece_size(p);
		// async_write copies the buffer synchronously (even when the write is
		// queued behind a fence), so these locals don't need to outlive the call.
		std::vector<char> const disk_bytes = generate_piece(p, len);
		// bit-invert so cached blocks differ from the phase 1 bytes on disk.
		std::vector<char> cache_bytes = disk_bytes;
		for (char& c : cache_bytes)
			c = char(~c);

		// block 0 is cached in every case except cache_miss. block 1 is cached
		// only when both blocks are (cache_hit) or it is the write queued behind
		// the fence (partial_fence); for partial it stays on disk so the read
		// becomes a partial_read.
		bool const block0_cached = (rc != read_case::cache_miss);
		bool const block1_cached = (rc == read_case::cache_hit || rc == read_case::partial_fence);

		if (block0_cached)
			// block 0 -> cache (inserted synchronously). For partial_fence this is
			// also the outstanding write that keeps the fence up below.
			disk_thread->async_write(
				storage,
				lt::peer_request{p, 0, block_size},
				cache_bytes.data(),
				std::shared_ptr<lt::disk_observer>(),
				[](lt::storage_error const&) {},
				lt::disk_job_flags_t{});

		if (rc == read_case::partial_fence)
		{
			// raise a storage fence; block 0's write is outstanding so it stays up
			disk_thread->async_clear_piece(
				storage, fence_piece, [&clears_done](lt::piece_index_t) { ++clears_done; });
			++clears_expected;
		}

		if (block1_cached)
			// block 1 -> cache directly (cache_hit) or queued behind the fence
			// (partial_fence, where its write is reposted into the cache when the
			// fence lowers, ahead of the parked read)
			disk_thread->async_write(
				storage,
				lt::peer_request{p, block_size, block_size},
				cache_bytes.data() + block_size,
				std::shared_ptr<lt::disk_observer>(),
				[](lt::storage_error const&) {},
				lt::disk_job_flags_t{});

		// unaligned read [start, start + block_size) spans block 0 and block 1.
		// Each half is verified against its own source: a cached block reads back
		// the inverted bytes, a disk-only block the phase 1 bytes.
		int const start = block_size / 2;
		int const length = block_size;
		std::vector<char> expected(static_cast<std::size_t>(length));
		for (int i = 0; i < length; ++i)
		{
			int const off = start + i;
			bool const from_cache = (off < block_size) ? block0_cached : block1_cached;
			expected[std::size_t(i)] = (from_cache ? cache_bytes : disk_bytes)[std::size_t(off)];
		}
		disk_thread->async_read(storage,
			lt::peer_request{p, start, length},
			[&reads_done, read_expected = std::move(expected)](
				lt::disk_buffer_holder b, lt::storage_error const& e) {
				TEST_CHECK(!e.ec);
				TEST_CHECK(std::memcmp(b.data(), read_expected.data(), read_expected.size()) == 0);
				++reads_done;
			});
		++reads_expected;
		disk_thread->submit_jobs();
	}
	drive([&] { return reads_done < reads_expected || clears_done < clears_expected; },
		"timeout (phase 2)");

	TEST_EQUAL(reads_done, reads_expected);

	// drain the cached blocks so the destructor's empty-cache assert holds
	int drained = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		disk_thread->async_clear_piece(storage, p, [&drained](lt::piece_index_t) { ++drained; });
	}
	disk_thread->submit_jobs();
	drive([&] { return drained < num_test_pieces; }, "timeout (drain)");
}

// In a v2 torrent the last piece of a file is short, and so is its last block.
// Peers may request the pad space following the file, which must read as zeros
// also while the piece is in the disk cache (pread_disk_io) or store buffer
// (mmap_disk_io), which only hold the short piece. With aio_threads=0,
// pread_disk_io has no thread to flush the cache, but mmap_disk_io executes
// writes immediately, so it only keeps them in the store buffer with a thread.
static void read_pad_space_impl(lt::disk_io_constructor_type disk_io, int const disk_threads)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::aio_threads, disk_threads);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);

	int const block_size = lt::default_block_size;
	int const piece_size = 4 * block_size;
	int const file_size = block_size + 17;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("read_pad_space_torrent/file-0", file_size, {});
	fs.add_file("read_pad_space_torrent/.pad/" + std::to_string(piece_size - file_size),
		piece_size - file_size,
		lt::file_storage::flag_pad_file);
	fs.add_file("read_pad_space_torrent/file-1", piece_size, {});
	fs.set_num_pieces(2);

	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "read_pad_space_store", false /*v1*/, true /*v2*/);

	auto const drive = [&ios](auto cond, char const* what) {
		auto const start = lt::aux::time_now();
		while (cond())
		{
			// without a disk thread holding an executor_work_guard, the
			// io_context stops every time it runs out of work
			ios.restart();
			ios.run_for(5ms);
			if (lt::aux::time_now() - start > 20s)
			{
				TEST_ERROR(what);
				break;
			}
		}
	};

	auto const write_piece = [&](lt::piece_index_t const p) {
		// async_write() copies the buffer, so it need not outlive the call
		std::vector<char> buffer = generate_piece(p, fs.piece_size2(p));
		for (int off = 0; off < int(buffer.size()); off += block_size)
		{
			disk_thread->async_write(
				storage,
				lt::peer_request{p, off, std::min(block_size, int(buffer.size()) - off)},
				buffer.data() + off,
				std::shared_ptr<lt::disk_observer>(),
				[](lt::storage_error const&) {},
				lt::disk_job_flags_t{});
		}
		return buffer;
	};

	int cleared = 0;
	auto const clear_piece = [&](lt::piece_index_t const p) {
		int const expect = cleared + 1;
		disk_thread->async_clear_piece(storage, p, [&cleared](lt::piece_index_t) { ++cleared; });
		disk_thread->submit_jobs();
		drive([&] { return cleared < expect; }, "timeout (clear)");
	};

	// make the pad space of the short block not read as zeros by chance
	write_piece(lt::piece_index_t{1});
	clear_piece(lt::piece_index_t{1});

	lt::piece_index_t const piece{0};
	std::vector<char> expected = write_piece(piece);
	expected.resize(std::size_t(piece_size), 0);

	int reads_done = 0;
	int reads_expected = 0;
	for (int const start : {
			 block_size / 2, // the full block and the short block
			 block_size, // the short block
			 block_size + 8, // the short block and the one following it
			 block_size + 17, // starts at the end of the file
			 2 * block_size, // past the last block of the piece
			 2 * block_size + 8,
			 3 * block_size,
		 })
	{
		disk_thread->async_read(storage,
			lt::peer_request{piece, start, block_size},
			[&, start](lt::disk_buffer_holder b, lt::storage_error const& e) {
				TEST_CHECK(!e.ec);
				char const* const want = expected.data() + start;
				TEST_CHECK(std::memcmp(b.data(), want, std::size_t(block_size)) == 0);
				++reads_done;
			});
		++reads_expected;
	}
	disk_thread->submit_jobs();
	drive([&] { return reads_done < reads_expected; }, "timeout (read)");
	TEST_EQUAL(reads_done, reads_expected);

	// drain the cached blocks so the destructor's empty-cache assert holds
	clear_piece(piece);

	disk_thread->abort(true);
}

#ifdef TORRENT_SIMULATE_SLOW_WRITE
// Regression test for a self-deadlock in pread_disk_io. When an
// async_clear_piece arrives while its piece is mid-flush, the clear is parked
// on the cached_piece_entry and dispatched from inside
// disk_cache::flush_piece_impl with the cache mutex held. pread_disk_io's
// clear-piece callback re-enters the cache (clear_piece_jobs ->
// add_completed_jobs -> schedule_flush -> disk_cache::flush_request), which
// re-locks that same (non-recursive) mutex and hangs the disk thread.
//
// The race is only deterministic with a widened flush window, so this test is
// only built (and only meaningful) in a simulate-slow=write configuration: the
// 100ms sleep in pread_storage::write keeps flushing_flag set long enough for
// the clear to reliably land mid-flush. Needs >= 2 disk threads -- one holds
// flushing_flag in the slow write while another services the clear-piece fence
// job and parks it.
static void clear_during_flush_impl(
	lt::disk_io_constructor_type disk_io, disk_test_mode_t const flags, int const piece_size)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 2);
	sett.set_int(lt::settings_pack::aio_threads, 2);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	std::cout << "clear_during_flush: " << ((flags & test_mode::v1) ? "v1 " : "")
			  << ((flags & test_mode::v2) ? "v2 " : "") << " piece_size: " << piece_size
			  << std::endl;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	int const file_size = piece_size * 4;
	fs.add_file("clear_during_flush_torrent/file-0", file_size, {});
	fs.set_num_pieces(int((file_size + piece_size - 1) / piece_size));

	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	std::string const name = "clear_during_flush_store";
	lt::renamed_files rf;
	lt::storage_params params{
		fs,
		rf,
		name,
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		bool(flags & test_mode::v1),
		bool(flags & test_mode::v2),
	};

	lt::storage_holder storage = disk_thread->new_torrent(params, std::shared_ptr<void>());

	bool const need_v1 = bool(flags & test_mode::v1);
	bool const need_v2 = bool(flags & test_mode::v2);
	int const block_size = std::min(lt::default_block_size, piece_size);

	int blocks_written = 0;
	int expect_written = 0;
	int hashes_done = 0;
	int expect_hashes = 0;
	int clears_done = 0;
	int expect_clears = 0;

	for (lt::piece_index_t p : fs.piece_range())
	{
		int const len = need_v1 ? fs.piece_size(p) : fs.piece_size2(p);
		std::vector<char> const buffer = generate_piece(p, len);
		for (int block = 0; block < len; block += block_size)
		{
			int const write_size = std::min(block_size, len - block);
			bool const last_block = (block + block_size >= len);
			lt::disk_job_flags_t const disk_flags =
				last_block ? lt::disk_interface::flush_piece : lt::disk_job_flags_t{};
			disk_thread->async_write(
				storage,
				lt::peer_request{p, block, write_size},
				buffer.data() + block,
				std::shared_ptr<lt::disk_observer>(),
				[&blocks_written](lt::storage_error const&) { ++blocks_written; },
				disk_flags);
			++expect_written;

			if (last_block)
			{
				int const blocks_in_piece = (len + block_size - 1) / block_size;
				auto v2_hashes = need_v2
					? std::make_shared<std::vector<lt::sha256_hash>>(std::size_t(blocks_in_piece))
					: std::make_shared<std::vector<lt::sha256_hash>>();
				lt::disk_job_flags_t const hash_flags =
					(need_v1 ? lt::disk_interface::v1_hash : lt::disk_job_flags_t{})
					| lt::disk_interface::flush_piece;
				disk_thread->async_hash(storage,
					p,
					lt::span<lt::sha256_hash>(*v2_hashes),
					hash_flags,
					[&hashes_done, v2_hashes](lt::piece_index_t,
						lt::sha1_hash const&,
						lt::storage_error const&) { ++hashes_done; });
				++expect_hashes;
			}
		}
		disk_thread->submit_jobs();

		// give a disk thread time to enter the slow flush for this piece, so
		// the clear below is observed while flushing_flag is set and gets
		// parked on the entry (the path that used to deadlock).
		std::this_thread::sleep_for(std::chrono::milliseconds(60));

		disk_thread->async_clear_piece(
			storage, p, [&clears_done](lt::piece_index_t) { ++clears_done; });
		++expect_clears;
		disk_thread->submit_jobs();
	}

	auto const start_time = lt::aux::time_now();
	auto const timeout = lt::seconds(20);
	while (blocks_written < expect_written || hashes_done < expect_hashes
		|| clears_done < expect_clears)
	{
		// see disk_io_test_suite_impl for why this polls with a short slice
		// instead of run_for(1s): a live worker thread's executor_work_guard
		// stops run_for() from ever returning early.
		ios.run_for(5ms);
		std::cout << "blocks_written: " << blocks_written << "/" << expect_written
				  << " hashes_done: " << hashes_done << "/" << expect_hashes
				  << " clears_done: " << clears_done << "/" << expect_clears << std::endl;

		if (lt::aux::time_now() - start_time > timeout)
		{
			TEST_ERROR("timeout (likely deadlock in clear-during-flush path)");
			break;
		}
	}

	TEST_EQUAL(blocks_written, expect_written);
	TEST_EQUAL(hashes_done, expect_hashes);
	TEST_EQUAL(clears_done, expect_clears);
}

static void clear_during_flush_suite(lt::disk_io_constructor_type disk_io)
{
	for (disk_test_mode_t flags : {test_mode::v1, test_mode::v2, test_mode::v1 | test_mode::v2})
	{
		for (int piece_size : {0x4000, 0x8000})
		{
			clear_during_flush_impl(disk_io, flags, piece_size);
		}
	}
}

#endif // TORRENT_SIMULATE_SLOW_WRITE

// Exercises dispatching a deferred clear_piece from inside the cache flush.
// Only deterministic (and only built) under simulate-slow=write; see
// clear_during_flush_impl.
TORRENT_TEST_DISK_IO(test_disk_io_clear_during_flush)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	clear_during_flush_suite(disk_io);
#else
	(void)disk_io;
#endif
}

TORRENT_TEST_DISK_IO(test_disk_io) { disk_io_test_suite(disk_io, 3); }

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
// the default cutoff leaves every file in test_disk_io unmapped, so run the
// suite again with every file memory mapped.
TORRENT_TEST(test_disk_io_mmap_cutoff)
{
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::mmap_file_size_cutoff, 0);
	disk_io_test_suite(lt::mmap_disk_io_constructor, 3, false, false, sett);
}
#endif

// same as test_pread_disk_io, but raises a fence (a no-op async_clear_piece)
// before each piece's writes, so the writes and the hash are queued behind the
// fence. This exercises that a piece's hash still reflects every write posted
// before it once the fence is lowered.
TORRENT_TEST_DISK_IO(test_pread_disk_io_fence) { disk_io_test_suite(disk_io, 3, true); }

TORRENT_TEST_DISK_IO(test_disk_io_hash2_before_flush) { hash2_before_flush_suite(disk_io); }

TORRENT_TEST_DISK_IO(test_disk_io_read_pad_space)
{
	for (int const disk_threads : {0, 1})
		read_pad_space_impl(disk_io, disk_threads);
}

// a flush pass completes the writes of each piece it flushes, not only the
// ones of the whole pass when it ends. Each write takes 100 ms under
// simulate-slow=write, so the pieces written after the first one complete at
// least 100 ms apart
TORRENT_TEST(pread_disk_io_flush_completes_each_piece)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	std::unique_ptr<lt::disk_interface> disk_thread = lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = lt::default_block_size;
	int const num_pieces = 5;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * num_pieces, {});
	fs.set_num_pieces(num_pieces);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_flush_completes_each_piece", true, false);
	auto const stop_guard =
		lt::aux::scope_end([&] { stop_test_torrent(*disk_thread, ios, storage); });

	// generated up front, so that the other pieces are cached while the first
	// one is written, and a single pass writes them one after the other
	std::vector<std::vector<char>> buffers;
	for (lt::piece_index_t const p : fs.piece_range())
		buffers.push_back(generate_piece(p, piece_size));

	std::vector<std::chrono::steady_clock::time_point> completed(
		static_cast<std::size_t>(num_pieces));
	int num_completed = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		auto const i = static_cast<std::size_t>(static_cast<int>(p));
		disk_thread->async_write(
			storage,
			lt::peer_request{p, 0, piece_size},
			buffers[i].data(),
			{},
			[&, i](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				completed[i] = std::chrono::steady_clock::now();
				++num_completed;
			},
			lt::disk_interface::flush_piece);
	}
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (num_completed < num_pieces)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(10))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(num_completed, num_pieces);

	auto const first = *std::min_element(completed.begin() + 1, completed.end());
	auto const last = *std::max_element(completed.begin() + 1, completed.end());
	TEST_CHECK(last - first >= std::chrono::milliseconds(200));
#endif
}

namespace {

// a complete piece is written without waiting for its hash job to complete,
// while the cache is far below its watermark. For v1 and hybrid pieces the v1
// hasher finishing the piece wakes a flushing thread, even with no hash job. A
// v2-only piece is woken by its hash job arriving, like the engine posts it
// right after the last block. With no hash threads, the v1 hasher runs inline
// on the thread inserting the block
void flush_complete_piece_before_hash(disk_test_mode_t const mode, int const hashing_threads)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, hashing_threads);
	std::unique_ptr<lt::disk_interface> const disk_thread =
		lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 2 * lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size, {});
	fs.set_num_pieces(1);
	lt::storage_holder const storage = add_test_torrent(*disk_thread,
		fs,
		"test_flush_complete_piece_before_hash",
		bool(mode & test_mode::v1),
		bool(mode & test_mode::v2));

	std::vector<char> const buffer = generate_piece(lt::piece_index_t{0}, piece_size);
	int writes_done = 0;
	auto const write_block = [&](int const block) {
		lt::peer_request req;
		req.piece = lt::piece_index_t{0};
		req.start = block * lt::default_block_size;
		req.length = lt::default_block_size;
		disk_thread->async_write(
			storage, req, buffer.data() + req.start, {}, [&](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				++writes_done;
			});
		disk_thread->submit_jobs();
	};

	// a generic thread flushes completed pieces every time it goes idle. Let it
	// go idle before the piece is complete, so only a wakeup can get it written
	write_block(0);
	ios.run_for(200ms);
	TEST_EQUAL(writes_done, 0);
	write_block(1);

	bool const v2_only = !(mode & test_mode::v1);
	std::vector<lt::sha256_hash> block_hashes(2);
	bool hashed = false;
	if (v2_only)
	{
		disk_thread->async_hash(storage,
			lt::piece_index_t{0},
			block_hashes,
			{},
			[&](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				hashed = true;
			});
		disk_thread->submit_jobs();
	}

	auto const start_time = lt::aux::time_now();
	while (writes_done < 2 || (v2_only && !hashed))
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > 5s)
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(writes_done, 2);
	TEST_EQUAL(cnt[lt::counters::num_blocks_written], 2);
}

} // anonymous namespace

TORRENT_TEST(pread_disk_io_flush_complete_piece_before_hash_v1)
{
	flush_complete_piece_before_hash(test_mode::v1, 1);
}
TORRENT_TEST(pread_disk_io_flush_complete_piece_before_hash_v2)
{
	flush_complete_piece_before_hash(test_mode::v2, 1);
}
TORRENT_TEST(pread_disk_io_flush_complete_piece_before_hash_hybrid)
{
	flush_complete_piece_before_hash(test_mode::v1 | test_mode::v2, 1);
}
TORRENT_TEST(pread_disk_io_flush_complete_piece_before_hash_inline_v1)
{
	flush_complete_piece_before_hash(test_mode::v1, 0);
}
TORRENT_TEST(pread_disk_io_flush_complete_piece_before_hash_inline_v2)
{
	flush_complete_piece_before_hash(test_mode::v2, 0);
}
TORRENT_TEST(pread_disk_io_flush_complete_piece_before_hash_inline_hybrid)
{
	flush_complete_piece_before_hash(test_mode::v1 | test_mode::v2, 0);
}

// with no disk threads, a flush pass runs on the thread that started it, and
// completing jobs from inside it runs the jobs a fence releases, which can
// start a nested pass. So the completions of a pass are delivered when it ends.
// The hash job is not submitted until the writes are posted, so the fence
// behind it stays up, the writes queue behind the fence, and one pass finds all
// of them ready
TORRENT_TEST(pread_disk_io_flush_no_disk_threads)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 0);
	sett.set_int(lt::settings_pack::hashing_threads, 1);
	std::unique_ptr<lt::disk_interface> disk_thread = lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = lt::default_block_size;
	int const num_pieces = 11;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * num_pieces, {});
	fs.set_num_pieces(num_pieces);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_flush_no_disk_threads", true, false);
	auto const stop_guard =
		lt::aux::scope_end([&] { stop_test_torrent(*disk_thread, ios, storage); });

	std::vector<std::vector<char>> buffers;
	for (lt::piece_index_t const p : fs.piece_range())
		buffers.push_back(generate_piece(p, piece_size));

	int fence_jobs_done = 0;
	disk_thread->async_hash(storage,
		lt::piece_index_t{0},
		{},
		lt::disk_interface::v1_hash,
		[&](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const&) {
			++fence_jobs_done;
		});
	disk_thread->async_clear_piece(
		storage, lt::piece_index_t{0}, [&](lt::piece_index_t) { ++fence_jobs_done; });

	int num_completed = 0;
	std::int64_t written_at_first_completion = -1;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == lt::piece_index_t{0})
			continue;
		auto const i = static_cast<std::size_t>(static_cast<int>(p));
		disk_thread->async_write(
			storage,
			lt::peer_request{p, 0, piece_size},
			buffers[i].data(),
			{},
			[&](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				if (num_completed++ == 0)
					written_at_first_completion = cnt[lt::counters::num_blocks_written];
			},
			lt::disk_interface::flush_piece);
	}
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (num_completed < num_pieces - 1 || fence_jobs_done < 2)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(20))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(num_completed, num_pieces - 1);
	TEST_EQUAL(written_at_first_completion, num_pieces - 1);
#endif
}

// pread_disk_io only: prepare_read()'s partial_read path and the fence/write-back
// cache forward-progress the partial_fence case exercises are specific to that
// backend.
TORRENT_TEST(disk_io_unaligned_read_cache_miss_pread)
{
	unaligned_cross_block_read_impl(lt::pread_disk_io_constructor, 0x8000, read_case::cache_miss);
}

TORRENT_TEST(disk_io_unaligned_read_cache_hit_pread)
{
	unaligned_cross_block_read_impl(lt::pread_disk_io_constructor, 0x8000, read_case::cache_hit);
}

TORRENT_TEST(disk_io_partial_read_pread)
{
	unaligned_cross_block_read_impl(lt::pread_disk_io_constructor, 0x8000, read_case::partial);
}

TORRENT_TEST(disk_io_partial_read_fence_pread)
{
	unaligned_cross_block_read_impl(
		lt::pread_disk_io_constructor, 0x8000, read_case::partial_fence);
}

// a hash job reads the blocks missing from the cache back in runs of
// consecutive blocks, at most 64 per read. The piece is put on disk before the
// storage is added, so neither hash of the missing blocks is known, and each
// read serves both. With blocks 0 and 5 cached, the reads are [1, 5), [6, 70)
// and [70, 128). The last one ends with the partial last block of file-0 and a
// pad file
TORRENT_TEST(pread_disk_io_coalesced_read_back)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	std::unique_ptr<lt::disk_interface> const disk_thread =
		lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const block_size = lt::default_block_size;
	int const piece_size = 128 * block_size;
	int const pad_size = 24 * 1024;
	int const file_size = piece_size - pad_size;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("coalesced_read_back/file-0", file_size, {});
	fs.add_file("coalesced_read_back/.pad/" + std::to_string(pad_size),
		pad_size,
		lt::file_storage::flag_pad_file);
	fs.add_file("coalesced_read_back/file-1", piece_size, {});
	fs.set_num_pieces(2);

	lt::piece_index_t const piece{0};
	std::vector<char> buffer = generate_piece(piece, piece_size);
	std::fill(buffer.begin() + file_size, buffer.end(), char(0));

	std::string const save_path = "coalesced_read_back_store"s;
	{
		lt::error_code ec;
		lt::create_directories(lt::combine_path(save_path, "coalesced_read_back"), ec);
		TEST_CHECK(!ec);
		ofstream f(lt::combine_path(save_path, "coalesced_read_back/file-0").c_str());
		f.write(buffer.data(), file_size);
	}

	lt::storage_holder const storage =
		add_test_torrent(*disk_thread, fs, save_path.c_str(), true, true);

	lt::hasher h1;
	h1.update(buffer);
	lt::sha1_hash const expected_v1 = h1.final();
	int const blocks_in_piece2 = fs.blocks_in_piece2(piece);
	TEST_EQUAL(blocks_in_piece2, 127);
	std::vector<lt::sha256_hash> expected_v2;
	for (int b = 0; b < blocks_in_piece2; ++b)
	{
		int const off = b * block_size;
		lt::hasher256 h2;
		h2.update({buffer.data() + off, std::min(block_size, file_size - off)});
		expected_v2.push_back(h2.final());
	}

	int writes_done = 0;
	for (int const block : {0, 5})
	{
		disk_thread->async_write(storage,
			lt::peer_request{piece, block * block_size, block_size},
			buffer.data() + block * block_size,
			{},
			[&](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				++writes_done;
			});
	}

	std::vector<lt::sha256_hash> v2_hashes(static_cast<std::size_t>(blocks_in_piece2));
	bool hashed = false;
	disk_thread->async_hash(storage,
		piece,
		v2_hashes,
		lt::disk_interface::v1_hash,
		[&](lt::piece_index_t, lt::sha1_hash const& h, lt::storage_error const& e) {
			TEST_CHECK(!e.ec);
			TEST_EQUAL(h, expected_v1);
			hashed = true;
		});
	disk_thread->submit_jobs();

	auto const wait_for = [&](auto const& done) {
		auto const start_time = lt::aux::time_now();
		while (!done())
		{
			ios.run_for(5ms);
			if (lt::aux::time_now() - start_time > 10s)
			{
				TEST_ERROR("timeout");
				break;
			}
		}
	};
	wait_for([&] { return hashed; });

	// release_files is a fence, the writes are flushed before it runs. Raising
	// it while the hash job is outstanding would flush and evict the cached
	// blocks before they are hashed
	bool released = false;
	disk_thread->async_release_files(storage, [&] { released = true; });
	disk_thread->submit_jobs();
	wait_for([&] { return released && writes_done == 2; });

	TEST_CHECK(hashed);
	for (int b = 0; b < blocks_in_piece2; ++b)
	{
		if (v2_hashes[std::size_t(b)] != expected_v2[std::size_t(b)])
			TEST_ERROR("v2 hash mismatch at block " + std::to_string(b));
	}
	TEST_EQUAL(cnt[lt::counters::num_read_ops], 3);
	TEST_EQUAL(cnt[lt::counters::num_read_back], 126);
}

// flushing a piece with missing blocks counts only the blocks that were written
TORRENT_TEST_DISK_IO(test_disk_io_num_blocks_written)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 4 * lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * 2, {});
	fs.set_num_pieces(2);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_torrent_store_blocks_written", true, false);

	std::vector<char> const buffer = generate_piece(lt::piece_index_t{0}, piece_size);
	int writes_done = 0;
	// blocks 0 and 2 of a four-block piece
	for (int const block : {0, 2})
	{
		lt::peer_request req;
		req.piece = lt::piece_index_t{0};
		req.start = block * lt::default_block_size;
		req.length = lt::default_block_size;
		disk_thread->async_write(
			storage, req, buffer.data() + req.start, {}, [&](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				++writes_done;
			});
	}
	// release_files is a fence, the writes are flushed before it runs
	bool released = false;
	disk_thread->async_release_files(storage, [&] { released = true; });
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (!released || writes_done < 2)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(10))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(writes_done, 2);
	TEST_EQUAL(cnt[lt::counters::num_blocks_written], 2);
}

// the back ends assert on an invalid index, the fallback is only reachable with
// asserts disabled
#if !TORRENT_USE_ASSERTS
// a job posted for a removed storage, or for an index that was never handed
// out, fails with operation_aborted
TORRENT_TEST_DISK_IO(test_disk_io_invalid_storage_index)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 2 * lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * 2, {});
	fs.set_num_pieces(2);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_torrent_store_invalid_index", true, false);
	lt::storage_index_t const removed = storage;
	storage.reset();
	TEST_CHECK(!storage);

	std::vector<char> const buffer(std::size_t(lt::default_block_size), 'A');
	lt::peer_request req;
	req.piece = lt::piece_index_t{0};
	req.start = 0;
	req.length = lt::default_block_size;

	auto const is_aborted = [](lt::storage_error const& e) {
		return e.ec == boost::asio::error::operation_aborted;
	};

	for (lt::storage_index_t const idx : {removed, lt::storage_index_t{1000}})
	{
		int completions = 0;
		int failed = 0;
		auto const check = [&](lt::storage_error const& e) {
			++completions;
			if (is_aborted(e))
				++failed;
		};

		disk_thread->async_read(
			idx, req, [&](lt::disk_buffer_holder, lt::storage_error const& e) { check(e); });
		TEST_CHECK(!disk_thread->async_write(
			idx, req, buffer.data(), {}, [&](lt::storage_error const& e) { check(e); }));
		disk_thread->async_hash(idx,
			req.piece,
			{},
			lt::disk_interface::v1_hash,
			[&](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const& e) { check(e); });
		disk_thread->async_hash2(idx,
			req.piece,
			0,
			{},
			[&](lt::piece_index_t, lt::sha256_hash const&, lt::storage_error const& e) {
				check(e);
			});
		disk_thread->async_rename_file(idx,
			0_file,
			"renamed",
			[&](std::string const&, lt::file_index_t, lt::storage_error const& e) { check(e); });
		disk_thread->async_set_file_priority(idx,
			{},
			[&](lt::storage_error const& e,
				lt::aux::vector<lt::download_priority_t, lt::file_index_t>) { check(e); });
		bool released = false;
		disk_thread->async_release_files(idx, [&] { released = true; });
		disk_thread->submit_jobs();

		int const num_jobs = 6;
		auto const start_time = lt::aux::time_now();
		while (!released || completions < num_jobs)
		{
			ios.run_for(5ms);
			if (lt::aux::time_now() - start_time > 10s)
			{
				TEST_ERROR("timeout");
				break;
			}
		}
		ios.restart();
		TEST_CHECK(released);
		TEST_EQUAL(completions, num_jobs);
		TEST_EQUAL(failed, num_jobs);
	}
	TEST_EQUAL(cnt[lt::counters::num_blocks_written], 0);
}
#endif // TORRENT_USE_ASSERTS

// like test_pread_disk_io_fence, but raises a SECOND, stacked fence in the
// middle of each piece (after its first block), leaving a partial piece queued
// between two fences. Exercises forward progress when a stacked fence is
// re-raised over the writes reposted by the fence ahead of it.
TORRENT_TEST_DISK_IO(test_pread_disk_io_stacked_fence)
{
	disk_io_test_suite(disk_io, 3, false, true);
}

// A storage fence owns writes until it lowers, so they have not reached the
// disk cache when async_write() returns. They still own receive buffers and
// must count towards max_queued_disk_bytes just like cached writes do.
namespace {
#ifdef TORRENT_SIMULATE_SLOW_WRITE
void fenced_writes_apply_back_pressure(bool const abort_while_fenced)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::max_queued_disk_bytes, 2 * lt::default_block_size);
	auto disk_thread = lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	lt::file_storage fs;
	fs.set_piece_length(lt::default_block_size);
	fs.add_file("fenced_back_pressure/file", 3 * lt::default_block_size, {});
	fs.set_num_pieces(3);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "fenced_back_pressure_store", true, false);

	int clears_done = 0;
	int writes_done = 0;
	auto observer = std::make_shared<counting_disk_observer>();
	std::vector<char> const buffer(std::size_t(lt::default_block_size), 'x');
	auto const on_write = [&](lt::storage_error const& e) {
		if (abort_while_fenced && e.ec)
			TEST_EQUAL(e.ec, lt::error_code(boost::asio::error::operation_aborted));
		else
			TEST_CHECK(!e.ec);
		++writes_done;
	};

	// Occupy the only disk thread in a slow write. This keeps the clear-piece
	// fence queued while the second write is synchronously parked behind it.
	bool const first = disk_thread->async_write(storage,
		lt::peer_request{0_piece, 0, lt::default_block_size},
		buffer.data(),
		observer,
		on_write,
		lt::disk_interface::flush_piece);
	TEST_EQUAL(first, false);
	disk_thread->submit_jobs();

	auto const write_deadline = lt::aux::time_now() + 10s;
	while (cnt[lt::counters::num_writing_threads] == 0 && lt::aux::time_now() < write_deadline)
		std::this_thread::sleep_for(1ms);
	TEST_CHECK(cnt[lt::counters::num_writing_threads] > 0);

	disk_thread->async_clear_piece(
		storage, 2_piece, [&clears_done](lt::piece_index_t) { ++clears_done; });
	bool const second = disk_thread->async_write(storage,
		lt::peer_request{1_piece, 0, lt::default_block_size},
		buffer.data(),
		observer,
		on_write,
		lt::disk_interface::flush_piece);

	TEST_EQUAL(second, true);
	TEST_EQUAL(observer->calls, 0);
	TEST_CHECK(cnt[lt::counters::blocked_disk_jobs] > 0);

	// A peer can disappear while its write is parked. Back-pressure must not
	// retain the observer or try to invoke it after destruction.
	auto expired_observer = std::make_shared<counting_disk_observer>();
	std::weak_ptr<lt::disk_observer> const weak_observer = expired_observer;
	TEST_CHECK(disk_thread->async_write(storage,
		lt::peer_request{2_piece, 0, lt::default_block_size},
		buffer.data(),
		expired_observer,
		on_write,
		lt::disk_interface::flush_piece));
	expired_observer.reset();
	TEST_CHECK(weak_observer.expired());

	disk_thread->submit_jobs();
	if (abort_while_fenced)
		disk_thread->abort(true);
	auto const deadline = lt::aux::time_now() + 20s;
	while ((clears_done != 1 || writes_done != 3 || observer->calls != 1)
		&& lt::aux::time_now() < deadline)
		ios.run_for(5ms);

	TEST_EQUAL(clears_done, 1);
	TEST_EQUAL(writes_done, 3);
	TEST_EQUAL(observer->calls, 1);
}
#endif // TORRENT_SIMULATE_SLOW_WRITE
}

TORRENT_TEST(pread_fenced_writes_apply_back_pressure)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	fenced_writes_apply_back_pressure(false);
	fenced_writes_apply_back_pressure(true);
#endif
}

// with disable_hash_checks a hash job must still flush and evict the piece,
// and the data must land on disk, without any hash being computed
static void test_skip_hash(lt::disk_io_constructor_type disk_io, bool const v1, bool const v2)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 1);
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_bool(lt::settings_pack::disable_hash_checks, true);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 4 * lt::default_block_size;
	int const num_pieces = 3;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * num_pieces, {});
	fs.set_num_pieces(num_pieces);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_torrent_skip_hash", v1, v2);

	// the setting is latched when the torrent is added, flipping it
	// afterwards must not re-enable hashing
	sett.set_bool(lt::settings_pack::disable_hash_checks, false);
	disk_thread->settings_updated();

	std::vector<std::vector<char>> buffers;
	for (lt::piece_index_t const p : fs.piece_range())
		buffers.push_back(generate_piece(p, piece_size));

	// request hashes the way the engine does, the backend is expected to
	// skip the work
	lt::disk_job_flags_t const hash_flags = lt::disk_interface::flush_piece
		| (v1 ? lt::disk_interface::v1_hash : lt::disk_job_flags_t{});
	lt::aux::vector<lt::sha256_hash> v2_hashes(v2 ? piece_size / lt::default_block_size : 0);

	int writes_done = 0;
	int hashes_done = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		auto const& buf = buffers[std::size_t(static_cast<int>(p))];
		// out of order, so nothing in the cache can rely on sequential arrival
		for (int b = piece_size / lt::default_block_size - 1; b >= 0; --b)
		{
			disk_thread->async_write(storage,
				lt::peer_request{p, b * lt::default_block_size, lt::default_block_size},
				buf.data() + b * lt::default_block_size,
				{},
				[&](lt::storage_error const& ec) {
					TEST_CHECK(!ec);
					++writes_done;
				});
		}
		disk_thread->async_hash(storage,
			p,
			v2_hashes,
			hash_flags,
			[&](lt::piece_index_t, lt::sha1_hash const& h, lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				if (ec)
					std::cout << "hash error: " << ec.ec.message() << std::endl;
				TEST_CHECK(h.is_all_zeros());
				++hashes_done;
			});
	}
	disk_thread->submit_jobs();

	int const expect_writes = num_pieces * piece_size / lt::default_block_size;
	auto const start_time = lt::aux::time_now();
	// a backend without worker threads holds no work on ios, so run_for()
	// leaves it stopped once the handlers have run
	ios.restart();
	for (;;)
	{
		ios.run_for(5ms);
		disk_thread->update_stats_counters(cnt);
		if (hashes_done == num_pieces && writes_done == expect_writes
			&& cnt[lt::counters::cached_blocks] == 0 && cnt[lt::counters::num_unhashed] == 0)
			break;
		if (lt::aux::time_now() - start_time > 10s)
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(hashes_done, num_pieces);
	TEST_EQUAL(writes_done, expect_writes);
	TEST_EQUAL(cnt[lt::counters::cached_blocks], 0);
	TEST_EQUAL(cnt[lt::counters::num_unhashed], 0);
	TEST_EQUAL(cnt[lt::counters::num_read_back], 0);
	for (auto const& h : v2_hashes)
		TEST_CHECK(h.is_all_zeros());

	// read it all back, the cache is empty so this comes from disk
	int reads_done = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		auto const& buf = buffers[std::size_t(static_cast<int>(p))];
		for (int b = 0; b < piece_size / lt::default_block_size; ++b)
		{
			disk_thread->async_read(storage,
				lt::peer_request{p, b * lt::default_block_size, lt::default_block_size},
				[&,
					expected = lt::span<char const>(buf).subspan(
						b * lt::default_block_size, lt::default_block_size)](
					lt::disk_buffer_holder h, lt::storage_error const& ec) {
					TEST_CHECK(!ec);
					TEST_CHECK(
						std::memcmp(h.data(), expected.data(), std::size_t(expected.size())) == 0);
					++reads_done;
				});
		}
	}
	disk_thread->submit_jobs();
	ios.restart();
	while (reads_done < expect_writes)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > 20s)
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(reads_done, expect_writes);
}

TORRENT_TEST_DISK_IO(test_disk_io_skip_hash_hybrid) { test_skip_hash(disk_io, true, true); }
TORRENT_TEST_DISK_IO(test_disk_io_skip_hash_v2) { test_skip_hash(disk_io, false, true); }
TORRENT_TEST_DISK_IO(test_disk_io_skip_hash_v1) { test_skip_hash(disk_io, true, false); }

// the last block of this piece is all pad and is never written, so the piece
// is not complete in the cache and its hash reads the pad from disk. The
// block that was written must still be flushed once the piece is hashed,
// without a flush_piece flag and without other disk jobs to trigger a flush
TORRENT_TEST_DISK_IO(test_disk_io_flush_after_hash_with_pad)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 1);
	sett.set_int(lt::settings_pack::aio_threads, 1);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 2 * lt::default_block_size;
	int const file_size = lt::default_block_size - 100;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file-0", file_size, {});
	fs.add_file("test-torrent/.pad/16484", piece_size - file_size, lt::file_storage::flag_pad_file);
	fs.add_file("test-torrent/file-1", piece_size, {});
	fs.set_num_pieces(2);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_torrent_store_pad", true, false);

	lt::piece_index_t const piece{0};
	std::vector<char> buffer = generate_piece(piece, piece_size);
	std::fill(buffer.begin() + file_size, buffer.end(), char(0));

	int writes_done = 0;
	disk_thread->async_write(storage,
		lt::peer_request{piece, 0, lt::default_block_size},
		buffer.data(),
		{},
		[&](lt::storage_error const& ec) {
			TEST_CHECK(!ec);
			++writes_done;
		});

	bool hashed = false;
	disk_thread->async_hash(storage,
		piece,
		{},
		lt::disk_interface::v1_hash,
		[&](lt::piece_index_t, lt::sha1_hash const& h, lt::storage_error const& ec) {
			TEST_CHECK(!ec);
			TEST_CHECK(h == lt::hasher(buffer).final());
			hashed = true;
		});
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (!hashed || writes_done < 1)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(10))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_CHECK(hashed);
	TEST_EQUAL(writes_done, 1);
}

namespace {

void set_read_job(lt::aux::pread_disk_job& j,
	std::shared_ptr<lt::aux::pread_storage> const& storage,
	lt::piece_index_t const piece,
	int const offset,
	int const size)
{
	j.flags = {};
	j.action = lt::aux::job::read{};
	j.storage = storage;
	auto& r = std::get<lt::aux::job::read>(j.action);
	r.piece = piece;
	r.offset = offset;
	r.buffer_size = std::uint16_t(size);
}

}

// Covers what collect_read_batch()'s predicate rejects, and that the expected
// end offset advances across merged jobs. Every other read test only ever
// queues a contiguous run of same-storage reads, so a predicate that stopped
// rejecting would go unnoticed there and hand peers the wrong bytes. The queue
// mechanics the predicate drives (stop at the first non-match, order, the
// match cap) are covered by test_fence.cpp's disk_io_thread_pool_extract_matching.
// collect_read_batch() only compares the storage pointer, piece and offset, so
// this runs against two storages instead of a disk_interface session, and
// nothing here touches the disk.
TORRENT_TEST(pread_disk_io_collect_read_batch)
{
	// m_files is held by reference, so fs has to outlive both storages
	lt::file_storage fs;
	fs.set_piece_length(lt::default_block_size);
	fs.add_file("test-torrent/file", lt::default_block_size, {});
	fs.set_num_pieces(1);

	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::renamed_files rf;
	lt::storage_params const params{
		fs,
		rf,
		"test_collect_read_batch",
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		true,
		false,
	};
	lt::aux::file_pool files;
	auto const storage_a = std::make_shared<lt::aux::pread_storage>(params, files);
	auto const storage_b = std::make_shared<lt::aux::pread_storage>(params, files);

	lt::io_context ios;
	lt::aux::disk_io_thread_pool pool(
		[](lt::aux::disk_io_thread_pool&, lt::executor_work_guard<lt::io_context::executor_type>) {
		},
		ios);

	// the expected end offset advances with each merged job, so a contiguous run
	// merges and the first non-contiguous job is rejected
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job test_job[3];
		set_read_job(test_job[0], storage_a, lt::piece_index_t(0), 16384, 16384);
		set_read_job(test_job[1], storage_a, lt::piece_index_t(0), 32768, 16384);
		set_read_job(test_job[2], storage_a, lt::piece_index_t(0), 65536, 16384); // gap

		for (auto& j : test_job)
			pool.push_back(&j);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		// ascending offsets, the order readv() fills the iovec in
		TEST_EQUAL(batch.size(), 2);
		TEST_CHECK(batch.first() == &test_job[0]);
		batch.pop_front();
		TEST_CHECK(batch.first() == &test_job[1]);
		batch.pop_front();

		TEST_CHECK(pool.pop_front() == &test_job[2]);
		TEST_CHECK(pool.empty());
	}

	// a job on a different storage never matches, even with a contiguous offset
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		set_read_job(other, storage_b, lt::piece_index_t(0), 16384, 16384);
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}

	// a job for a different piece never matches
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		set_read_job(other, storage_a, lt::piece_index_t(1), 16384, 16384);
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}

	// a non-read job never matches, even with a matching storage/piece/offset
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		other.flags = {};
		other.storage = storage_a;
		other.action = lt::aux::job::write{};
		auto& w = std::get<lt::aux::job::write>(other.action);
		w.piece = lt::piece_index_t(0);
		w.offset = 16384;
		w.buffer_size = 16384;
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}

	// an aborted read job never matches, even with a matching storage/piece/offset
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		set_read_job(other, storage_a, lt::piece_index_t(0), 16384, 16384);
		other.flags |= lt::aux::disk_job::aborted;
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}
}
