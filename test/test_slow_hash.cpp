/*

Copyright (c) 2024-2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

// Tests that require TORRENT_SIMULATE_SLOW_HASH to produce reliable results.
// Build and run this file in a slow-hash configuration to exercise the
// concurrent hash-job retry path without making the rest of the test suite
// take many minutes.

#ifndef TORRENT_SIMULATE_SLOW_HASH

#include "test.hpp"
TORRENT_TEST(slow_hash_tests_skipped) {}

#else // TORRENT_SIMULATE_SLOW_HASH

#include <fstream>
#include <iostream>
#include <thread>
#include <chrono>
#include "test.hpp"
#include "disk_io_test.hpp"
#include "setup_transfer.hpp"
#include "test_utils.hpp"
#include "disk_cache_test_utils.hpp"
#include "libtorrent/disk_interface.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/torrent_handle.hpp"
#include "settings.hpp"

using lt::span;
using namespace lt;
using namespace lt::aux;
using namespace std::chrono_literals;

namespace {

// for kicks that must not complete a parked clear_piece
void no_clear(jobqueue_t, disk_job*) { TEST_ERROR("unexpected clear_piece"); }

// Exercise the retry path in the disk I/O thread loop: when kick_hasher stalls
// mid-piece (block 1 absent from cache) while a hash job is parked on the piece
// with in_progress set, the job must be re-queued directly — not via add_job(),
// which asserts that in_progress is clear.
//
// Setup (aio_threads=1, hashing_threads=2):
//   1. Pre-create the file with the full piece data on disk so the retried hash
//      job can read block 1.  Block 1 is never inserted into the cache.
//   2. Call async_hash before inserting any block: the piece is not in the cache,
//      so try_hash_piece() returns post_job and the job is enqueued via add_job()
//      with in_progress=true.
//   3. Write block 0 without flush_piece -> its buffer stays in cache.
//      insert() sets needs_hasher_kick_flag and calls interrupt() on the hash pool,
//      waking one hash thread (A) which runs kick_pending_hashers -> kick_hasher.
//   4. submit_jobs() wakes hash thread B, which picks up the hash job, calls
//      do_job(hash) -> hash_piece -> sees hashing_flag set by A -> parks the job
//      (in_progress is still set) in e.hash_job and returns job_deferred.
//   5. Hash thread A finishes block 0 (slow, ~1.6 s), checks block 1 -> absent
//      -> stalls, extracts the parked job into retry_jobs.
//      Old code: add_job(j, false) asserts.  New code: push_back works.
//   6. The retried hash job reads block 1 from the pre-created file and completes.
void hash_job_retry_test(lt::disk_io_constructor_type disk_io
	, std::string const& save_path)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 2);
	sett.set_int(lt::settings_pack::aio_threads, 1);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 2 * lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-retry/file-0", piece_size, {});
	fs.set_num_pieces(1);

	// Step 1: pre-create the file so the retried hash job can read block 1.
	// Block 1 is never inserted into the cache; kick_hasher hashes block 0 from
	// cache, stalls on block 1, and the retried hash job reads block 1 from disk.
	std::vector<char> const piece_buf = generate_piece(lt::piece_index_t(0), piece_size);
	{
		lt::error_code ec;
		lt::create_directory(save_path, ec);
		if (ec && ec != boost::system::errc::file_exists)
			std::cout << "ERROR: create_directory(" << save_path << "): " << ec.message() << "\n";
		std::string const dir = save_path + "/test-retry";
		lt::create_directory(dir, ec);
		if (ec && ec != boost::system::errc::file_exists)
			std::cout << "ERROR: create_directory(" << dir << "): " << ec.message() << "\n";
		std::ofstream f(dir + "/file-0", std::ios::binary);
		if (!f)
			std::cout << "ERROR: failed to open " << dir << "/file-0\n";
		f.write(piece_buf.data(), piece_size);
	}

	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::renamed_files rf;
	lt::storage_params params{
		fs,
		rf,
		save_path,
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		true,  // v1
		false, // v2
	};

	lt::storage_holder storage = disk_thread->new_torrent(params
		, std::shared_ptr<void>());

	int hashes_done = 0;

	// Step 2: issue async_hash before inserting any block.
	// The piece is not yet in the cache so try_hash_piece() returns post_job,
	// and the job is dispatched via add_job() with in_progress=true.
	std::vector<lt::sha256_hash> v2_hashes;
	disk_thread->async_hash(storage, lt::piece_index_t(0)
		, lt::span<lt::sha256_hash>(v2_hashes)
		, lt::disk_interface::v1_hash | lt::disk_interface::flush_piece
		, [&](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const& e) {
			if (e.ec)
				std::cout << "ERROR: hash failed: " << e.ec.message() << "\n";
			++hashes_done;
		});

	// Step 3: write block 0 without flush_piece so its buffer stays in cache.
	// insert() sets needs_hasher_kick_flag and calls interrupt() on the hash pool,
	// waking hash thread A to run kick_pending_hashers -> kick_hasher (slow).
	disk_thread->async_write(storage
		, lt::peer_request{lt::piece_index_t(0), 0, lt::default_block_size}
		, piece_buf.data()
		, std::shared_ptr<lt::disk_observer>()
		, [](lt::storage_error const&) {}
		, lt::disk_job_flags_t{});

	// Step 4: wake hash thread B so it can pick up the hash job and park it.
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	auto const timeout = lt::seconds(30);
	while (hashes_done < 1)
	{
		ios.run_for(std::chrono::seconds(1));
		std::cout << "hashes_done: " << hashes_done << "/1\n";
		if (lt::aux::time_now() - start_time > timeout)
		{
			TEST_ERROR("timeout");
			break;
		}
	}

	TEST_EQUAL(hashes_done, 1);
}

// add_piece() dispatches a block write and, once the piece's blocks are all
// written, a verify_piece() hash job. force_recheck(), called immediately
// afterward with no wait, resets the picker (bumping its generation) while
// both are still outstanding: the write completes fast (only hashing is
// slowed by TORRENT_SIMULATE_SLOW_HASH), but the hash job takes over a
// second. Both stale completions must be ignored rather than corrupting the
// fresh picker state. Once the recheck settles, its own (current-generation)
// re-verification of the target piece must still find and keep the data
// add_piece() genuinely wrote to disk, proving the race didn't corrupt
// anything.
void force_recheck_race_add_piece_test(
	lt::disk_io_constructor_type disk_io, std::string const& save_path)
{
	error_code ec;
	settings_pack sett = settings();
	sett.set_str(settings_pack::listen_interfaces, test_listen_interface());
	sett.set_bool(settings_pack::enable_upnp, false);
	sett.set_bool(settings_pack::enable_natpmp, false);
	sett.set_bool(settings_pack::enable_lsd, false);
	sett.set_bool(settings_pack::enable_dht, false);
	// checking_mem_usage defaults to 256, which (at one block per piece)
	// dispatches every piece's hash job in a single start_checking() batch.
	// Force genuine staggering (2 pieces outstanding at a time, the floor
	// from hashing_threads) so start_checking() only reaches the target
	// piece well after add_piece()'s original job for it has finished.
	sett.set_int(settings_pack::checking_mem_usage, 1);
	sett.set_int(settings_pack::hashing_threads, 1);
	session_params sp(sett);
	sp.disk_io_constructor = disk_io;
	session ses1(sp);

	int const piece_size = lt::default_block_size;
	// start_checking() always keeps at least 2 pieces outstanding at once
	// (hashing_threads * 2, floored at 2), so with too few pieces its own
	// re-check of the last piece would be dispatched while add_piece()'s
	// original job for it is still outstanding -- colliding with a separate,
	// pre-existing disk_cache limitation (one hash job per piece at a time)
	// unrelated to this fix. Enough pieces gives that original job (~1.6s)
	// plenty of time to finish before start_checking() works its way there.
	int const num_pieces = 8;
	piece_index_t const target_piece{num_pieces - 1};
	add_torrent_params param =
		::create_torrent(nullptr, "temporary", piece_size, num_pieces, false);
	param.flags &= ~torrent_flags::paused;
	param.flags &= ~torrent_flags::auto_managed;
	param.save_path = save_path;
	torrent_handle tor1 = ses1.add_torrent(param, ec);
	if (ec)
		std::printf("add_torrent: %s\n", ec.message().c_str());

	wait_for_listen(ses1, "ses1");

	// add_piece() refuses to run while the initial resume-data check is
	// still in progress; wait for it to finish first, rather than relying
	// on wait_for_listen() (an unrelated, session-level signal) to have
	// given it enough time by chance.
	for (int i = 0; i < 300; ++i)
	{
		print_alerts(ses1, "ses1");
		torrent_status const st = tor1.status();
		if (st.state != torrent_status::checking_files
			&& st.state != torrent_status::checking_resume_data)
			break;
		std::this_thread::sleep_for(100ms);
	}

	// matches the content create_torrent() generates, so the hash check
	// (once it actually runs) passes.
	std::vector<char> piece_data(static_cast<std::size_t>(piece_size));
	for (int i = 0; i < piece_size; ++i)
		piece_data[static_cast<std::size_t>(i)] = char((i % 26) + 'A');

	tor1.add_piece(target_piece, piece_data.data());
	tor1.force_recheck();

	bool settled = false;
	for (int i = 0; i < 600; ++i)
	{
		print_alerts(ses1, "ses1");
		torrent_status const st = tor1.status();
		if (st.state != torrent_status::checking_files
			&& st.state != torrent_status::checking_resume_data)
		{
			settled = true;
			break;
		}
		std::this_thread::sleep_for(100ms);
	}
	TEST_CHECK(settled);

	bool have_target_piece = false;
	for (int i = 0; i < 300; ++i)
	{
		print_alerts(ses1, "ses1");
		torrent_status const st = tor1.status(torrent_handle::query_pieces);
		if (st.pieces.size() > 0 && st.pieces[target_piece])
		{
			have_target_piece = true;
			break;
		}
		std::this_thread::sleep_for(100ms);
	}
	TEST_CHECK(have_target_piece);
}

// try_hash_piece is called while kick_pending_hashers is mid-run:
// the hash job is hung on the piece (job_queued) and dispatched by the hasher
// once it completes. This exercises the concurrent path in kick_hasher where
// hash_job is non-null when hashing finishes.
void test_hash_job_dispatched_by_hasher(test_mode_t const mode)
{
	cache_fixture f(1, mode);
	f.insert(0_piece, 0);

	std::vector<sha256_hash> block_hashes(bool(mode & test_mode::v2) ? 1 : 0);
	auto hash_job = std::make_unique<pread_disk_job>();
	hash_job->action = job::hash{
		{}, 0_piece,
		span<sha256_hash>{block_hashes.data(), int(block_hashes.size())},
		sha1_hash{}
	};

	jobqueue_t completed, retry;

	// With slow hashing each block takes ~1.6 s. Run both the v1 hasher
	// (kick_pending_hashers) and the v2 drain on the same thread, mirroring
	// pread_disk_io::thread_fun, so a v2-only piece has a hashing window
	// too. Call try_hash_piece after a short sleep so the hasher is
	// reliably mid-run.
	std::thread t([&]() {
		f.cache.kick_pending_hashers(completed, retry, no_clear);
		f.cache.drain_v2_hash_queue(
			[&block_hashes](std::shared_ptr<lt::aux::pread_storage> const&,
				lt::piece_index_t,
				int const block,
				lt::sha256_hash const& h) {
				if (block < int(block_hashes.size())) block_hashes[std::size_t(block)] = h;
			},
			retry,
			[](jobqueue_t, disk_job*) {});
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(50));

	auto const result = f.cache.try_hash_piece(f.loc(0_piece), hash_job.get());
	t.join();

	// try_hash_piece parks the job in all three modes: v1/hybrid via the
	// hashing_flag branch (kick_hasher mid-run), v2-only via the v2_pending
	// branch (drain mid-run). The dispatched job lands in completed for
	// v1-only (kick_hasher's main path) and in retry for v2 and hybrid
	// (kick_hasher routes hybrid through retry; the v2-only drain posts
	// the hung job there too).
	TEST_EQUAL(result, disk_cache::hash_result::job_queued);
	auto& dispatched = bool(mode & test_mode::v2) ? retry : completed;
	TEST_EQUAL(dispatched.size(), 1);

	if (mode & test_mode::v1)
		TEST_CHECK(!std::get<job::hash>(hash_job->action).piece_hash.is_all_zeros());
	for (auto const& h : block_hashes)
		TEST_CHECK(!h.is_all_zeros());

	if (!(mode & test_mode::v1))
	{
		// v2-only: the dispatched job goes to retry; in production
		// pread_disk_io re-runs do_job(hash) which calls hash_piece,
		// whose scope_end sets piece_hash_returned_flag and lets pass-1
		// evict. The fixture doesn't drive that path, so the cpe stays
		// in the cache without the flag set -- skip the eviction check.
		return;
	}
	TEST_EQUAL(f.flush(), 1);
	TEST_EQUAL(int(f.cache.size()), 0);
}

// kick_hasher advances the cursor as far as it can (block 0 present) then
// stalls because block 1 is absent from the cache. A hash job that was hung
// on the piece while hashing_flag was set must come back in retry_jobs so
// pread_disk_io can re-dispatch it (e.g. to read the missing block from disk).
void test_hash_job_retry_when_piece_incomplete(test_mode_t const mode)
{
	// 2-block piece; insert only block 0. kick_hasher will hash block 0,
	// reach cursor=1, find block 1 absent, and stop without completing.
	cache_fixture f(2, mode);
	f.insert(0_piece, 0);

	std::vector<sha256_hash> block_hashes(bool(mode & test_mode::v2) ? 2 : 0);
	auto hash_job = std::make_unique<pread_disk_job>();
	hash_job->action = job::hash{
		{}, 0_piece,
		span<sha256_hash>{block_hashes.data(), int(block_hashes.size())},
		sha1_hash{}
	};

	jobqueue_t completed, retry;

	// Slow hashing gives us a wide window. Run the hasher and the v2 drain
	// on the same thread, park the hash job while hashing_flag is set, then
	// let the hasher finish.
	std::thread t([&]() {
		f.cache.kick_pending_hashers(completed, retry, no_clear);
		f.cache.drain_v2_hash_queue(
			[&block_hashes](std::shared_ptr<lt::aux::pread_storage> const&,
				lt::piece_index_t,
				int const block,
				lt::sha256_hash const& h) {
				if (block < int(block_hashes.size())) block_hashes[std::size_t(block)] = h;
			},
			retry,
			[](jobqueue_t, disk_job*) {});
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(50));

	// For v1/hybrid the hasher has set hashing_flag and block 1 is absent,
	// so it will stall at cursor=1; try_hash_piece parks the job
	// (job_queued) and the retry mechanism handles the case where the
	// hasher can't complete. For v2-only the drain is mid-run and
	// v2_pending > 0 parks the job through the same job_queued path.
	auto const result = f.cache.try_hash_piece(f.loc(0_piece), hash_job.get());
	// v1/hybrid: parked via hashing_flag (kick_hasher mid-run).
	// v2-only: parked via v2_pending (drain mid-run).
	TEST_EQUAL(result, disk_cache::hash_result::job_queued);
	t.join();

	// v1/hybrid: kick_hasher hashed block 0 (cursor=1) but stopped because
	// block 1 is absent, and posted the hung job to retry.
	// v2-only: drain processed block 0's queue entry, found the hung
	// hash_job, and posted it to retry. Either way the job lands in retry.
	TEST_EQUAL(completed.size(), 0);
	TEST_EQUAL(retry.size(), 1);
	TEST_CHECK(retry.pop_front() == hash_job.get());

	// Insert block 1, run the hasher to completion, then flush.
	f.insert(0_piece, 1);
	f.kick_hashers();
	TEST_EQUAL(f.flush(), 2);
	TEST_EQUAL(int(f.cache.size()), 0);
}

// Exercises phase 3 of flush_to_disk - the "drop held-alive" pass.
//
// After a block is written to disk we usually keep its buffer in the cache so
// the piece hash can be computed in-memory rather than read back from disk.
// kick_hasher naturally releases these buffers as it hashes past them, but if
// the hasher cursor can't advance (e.g. v1 SHA-1 is blocked on a missing
// earlier block), they sit pinned in the cache. Phase 3 evicts them anyway
// when the cache is full and we need the room - sacrificing the read-back
// optimization is cheaper than letting back-pressure stall the producer.
//
// Setup: a 3-block piece with blocks 0 and 2 inserted (block 1 missing).
// The hasher thread runs kick_pending_hashers; under slow-hash it spends
// ~1.6s in each hash update, holding hashing_flag with hasher_cursor=0.
// During that window the main thread calls flush_to_disk(target=0): phase 4
// flushes blocks 0 and 2 via flush_piece_impl, and because hashing_flag is
// set and both block indices are >= hasher_cursor, both transition to the
// held-alive state (disk_buffer_ref{buf}) - m_blocks does NOT drop.
// When kick_hasher finishes, cursor=1 (block 0 hashed contiguously, block 1
// missing stops it). Its cleanup pass over [0, 1) reclaims block 0. Block 2
// (index 2 >= cursor=1) is left held-alive.
// A subsequent flush_to_disk's phase 3 must free block 2's buffer with no
// disk I/O - the data has already been written.
void test_drop_held_alive_buffers(test_mode_t const mode)
{
	// The held-alive mechanism only applies to v1 pieces: kick_hasher pins
	// block buffers until the SHA-1 hasher reaches them. For pieces with
	// any v2 component (v2-only or hybrid) the insert path moves wjob.buf
	// into m_v2_hash_queue, so cbe never owns the buffer; the data is
	// owned by the queue entry and freed by drain_v2_hash_queue.
	if (mode & test_mode::v2) return;

	cache_fixture f(3, mode);
	f.insert(0_piece, 0);
	f.insert(0_piece, 2);
	TEST_EQUAL(int(f.cache.size()), 2);
	TEST_EQUAL(f.alloc.live, 2);

	jobqueue_t completed, retry;

	std::thread hasher_thread([&]() { f.cache.kick_pending_hashers(completed, retry, no_clear); });
	// Wait until kick_hasher has released the mutex inside its slow hash
	// update. The 50ms is comfortably inside the ~1.6s slow-hash window.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));

	// Flush while hashing_flag is set on the piece and hasher_cursor=0.
	// In phase 4 of flush_to_disk, flush_piece_impl flushes blocks 0 and 2;
	// the needed_by_hasher branch puts both into the held-alive state.
	TEST_EQUAL(f.flush(), 2);

	hasher_thread.join();

	// kick_hasher hashed block 0 contiguously (cursor advanced to 1), then
	// hit the gap at block 1 and stopped. Its cleanup pass over [0, 1)
	// released block 0's held-alive buffer. Block 2 remains held-alive at
	// index 2 >= cursor=1 - exactly the state phase 3 is meant to clean up.
	TEST_EQUAL(int(f.cache.size()), 1);
	TEST_EQUAL(f.alloc.live, 1);

	// Phase 3 of flush_to_disk reclaims block 2's held-alive buffer.
	// No write_jobs remain, so the flush callback returns 0.
	TEST_EQUAL(f.flush(), 0);
	TEST_EQUAL(int(f.cache.size()), 0);
	TEST_EQUAL(f.alloc.live, 0);

	jobqueue_t aborted;
	TEST_CHECK(f.cache.try_clear_piece(f.loc(0_piece), nullptr, aborted));
	TEST_CHECK(aborted.empty());
}

// try_clear_piece() arrives while a hasher thread holds hashing_flag (mutex
// released mid-hash), as on the disk-write-failure path. The clear must be
// parked rather than run clear_piece_impl() under the hasher, and the hasher
// completes it once it drops hashing_flag.
void test_clear_piece_during_hashing(test_mode_t const mode)
{
	if (!(mode & test_mode::v1)) return; // v2-only has no hashing_flag

	cache_fixture f(2, mode);
	f.insert(0_piece, 0);
	f.insert(0_piece, 1);

	auto clear_job = std::make_unique<pread_disk_job>();
	clear_job->action = job::clear_piece{{}, 0_piece};

	jobqueue_t completed, retry;
	std::thread hasher_thread(
		[&]() { f.cache.kick_pending_hashers(completed, retry, f.capture_clear()); });

	// Give the hasher time to set hashing_flag and release the mutex inside
	// its slow-hash update. The window is ~1.6s per block; 50ms is well inside.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));

	jobqueue_t cb_aborted;
	bool const cb_immediate = f.cache.try_clear_piece(f.loc(0_piece), clear_job.get(), cb_aborted);
	TEST_CHECK(!cb_immediate);
	TEST_CHECK(cb_aborted.empty());

	hasher_thread.join();

	TEST_EQUAL(f.cleared_jobs.size(), 1);
	if (!f.cleared_jobs.empty())
		TEST_EQUAL(f.cleared_jobs[0], clear_job.get());
	// neither block was flushed, so the clear aborts both write jobs
	TEST_EQUAL(f.aborted_jobs.size(), 2);
	TEST_EQUAL(int(f.cache.size()), 0);
	TEST_EQUAL(f.flush(), 0);
}

// A clear parked because the piece was flushing must not run when that flush
// ends while a hasher is still reading the piece's buffers. The hasher
// completes it instead.
void test_clear_piece_flush_ends_during_hashing(test_mode_t const mode)
{
	if (!(mode & test_mode::v1))
		return; // v2-only has no hashing_flag

	cache_fixture f(2, mode);
	f.insert(0_piece, 0);
	f.insert(0_piece, 1);

	auto const clear_job = std::make_unique<pread_disk_job>();
	clear_job->action = job::clear_piece{{}, 0_piece};

	// the hasher gets its own sink, the fixture's is written by the flush
	// thread and is only safe to read once that has been joined
	std::vector<disk_job*> hasher_cleared;
	jobqueue_t hasher_aborted;
	jobqueue_t completed, retry;
	std::thread hasher_thread([&]() {
		f.cache.kick_pending_hashers(completed, retry, [&](jobqueue_t aborted, disk_job* clear) {
			if (clear)
				hasher_cleared.push_back(clear);
			hasher_aborted.append(std::move(aborted));
		});
	});
	std::this_thread::sleep_for(50ms);

	held_flush flush(f);

	jobqueue_t cb_aborted;
	bool const cb_immediate = f.cache.try_clear_piece(f.loc(0_piece), clear_job.get(), cb_aborted);
	TEST_CHECK(!cb_immediate);
	TEST_CHECK(cb_aborted.empty());

	flush.release();
	TEST_CHECK(f.cleared_jobs.empty());
	TEST_CHECK(f.aborted_jobs.empty());

	hasher_thread.join();

	TEST_EQUAL(hasher_cleared.size(), 1);
	if (!hasher_cleared.empty())
		TEST_EQUAL(hasher_cleared[0], clear_job.get());
	// the flush took both write jobs, nothing is left to abort
	TEST_CHECK(hasher_aborted.empty());
	TEST_EQUAL(int(f.cache.size()), 0);
	TEST_EQUAL(f.alloc.live, 0);
}

// Regression test for tearing down a storage while a hasher is running.
//
// flush_storage() is called to tear down a storage while a hasher thread
// holds hashing_flag (mutex released mid-hash). flush_storage() must NOT
// free or erase the piece entry while the hasher is accessing ph and
// block_hashes; it only flushes the dirty blocks to disk and leaves the
// piece in place.
//
// hashing_flag is set by kick_pending_hashers, which only kicks v1/hybrid
// pieces. v2-only pieces have no hashing_flag (their work happens in
// drain_v2_hash_queue), so they don't exercise this race.
void test_flush_storage_during_hashing(test_mode_t const mode)
{
	if (!(mode & test_mode::v1)) return;

	// 2-block piece so the hasher has real work to do.
	cache_fixture f(2, mode);
	f.insert(0_piece, 0);
	f.insert(0_piece, 1);

	jobqueue_t completed, retry;

	// With slow hashing each block takes ~1.6 s. Run the hasher in a
	// background thread so flush_storage() races with it.
	std::thread hasher_thread([&]() { f.cache.kick_pending_hashers(completed, retry, no_clear); });

	// Give the hasher time to set hashing_flag and release the mutex.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));

	// flush_storage() sees hashing_flag set: it flushes the blocks to disk
	// and returns WITHOUT erasing the piece entry.
	f.flush_storage_for();

	// The hasher thread is still running; the piece entry must still exist.
	TEST_CHECK(f.cache.size() > 0);

	hasher_thread.join();

	// flush_storage() only flushes, it never erases. remove_storage() does the
	// actual teardown: it frees any remaining buffers and erases every piece.
	jobqueue_t const aborted = f.remove_storage_for();
	TEST_CHECK(aborted.empty());

	TEST_EQUAL(int(f.cache.size()), 0);
	TEST_EQUAL(f.alloc.live, 0);
}

// Exercises kick_hasher's keep_going path: a 3-block piece with the middle
// block missing stalls the hasher at the hole. The test fills block 1 while
// the hasher is asleep inside slow-hash's ctx.update(buf0), so the relock
// sees blocks[1].data() and goes to keep_going to hash the rest of the piece.
void test_kick_hasher_keep_going_fills_hole(test_mode_t const mode)
{
	// The bug lives on the v1 hasher cursor path. v2-only pieces have no
	// hashing_flag (their work is in drain_v2_hash_queue), so they don't
	// reach kick_hasher's keep_going loop at all.
	if (!(mode & test_mode::v1)) return;

	cache_fixture f(3, mode);
	f.insert(0_piece, 0);
	f.insert(0_piece, 2);

	jobqueue_t completed, retry;
	std::thread hasher_thread([&]() { f.cache.kick_pending_hashers(completed, retry, no_clear); });

	// Wait until kick_hasher has released the mutex inside its slow-hash
	// update on block 0. 50ms is comfortably inside the ~1.6s slow window.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));

	// Fill the hole while the hasher is still feeding block 0 into ph.
	// When it relocks it will see blocks[1].data() and goto keep_going --
	// the path that walks into the stale tail of blocks_storage.
	f.insert(0_piece, 1);

	hasher_thread.join();

	// For hybrid pieces every insert also pushed a v2 queue entry that
	// owns the buffer; drain those so cache.size() / alloc.live can drop
	// to zero after the flush below.
	if (mode & test_mode::v2) f.kick_hashers();

	// Post-fix: cursor reached exactly blocks_in_piece without re-feeding
	// any block, so all 3 write_jobs are still pending and flush picks
	// them all up.
	TEST_EQUAL(f.flush(), 3);
	TEST_EQUAL(int(f.cache.size()), 0);
	TEST_EQUAL(f.alloc.live, 0);
}
}

namespace {

// a v2-only piece is written as soon as its hash job arrives, while its
// blocks are still being hashed
void v2_flush_before_hash_completes()
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, 1);
	std::unique_ptr<lt::disk_interface> const disk_thread =
		lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 2 * lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-v2-flush/file", piece_size, {});
	fs.set_num_pieces(1);
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::renamed_files rf;
	lt::storage_params const params{
		fs,
		rf,
		"test_v2_flush_before_hash_completes",
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		false, // v1
		true, // v2
	};
	lt::storage_holder const storage = disk_thread->new_torrent(params, std::shared_ptr<void>());

	std::vector<char> const buffer = generate_piece(lt::piece_index_t{0}, piece_size);
	int writes_done = 0;
	int writes_done_at_hash = -1;
	for (int const block : {0, 1})
	{
		lt::peer_request const req{
			lt::piece_index_t{0}, block * lt::default_block_size, lt::default_block_size};
		disk_thread->async_write(
			storage, req, buffer.data() + req.start, {}, [&](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				++writes_done;
			});
	}
	std::vector<lt::sha256_hash> block_hashes(2);
	disk_thread->async_hash(storage,
		lt::piece_index_t{0},
		block_hashes,
		{},
		[&](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const& ec) {
			TEST_CHECK(!ec);
			writes_done_at_hash = writes_done;
		});
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (writes_done_at_hash < 0)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > 30s)
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(writes_done_at_hash, 2);
}

} // anonymous namespace

TORRENT_TEST(pread_disk_io_v2_flush_before_hash_completes) { v2_flush_before_hash_completes(); }

TORRENT_TEST_DISK_IO(hash_job_retry) { hash_job_retry_test(disk_io, "test_hash_retry"); }

TORRENT_TEST_DISK_IO(force_recheck_race_add_piece)
{
	force_recheck_race_add_piece_test(disk_io, "test_recheck_race_add_piece");
}

TORRENT_TEST(hash_job_dispatched_v1) { test_hash_job_dispatched_by_hasher(test_mode::v1); }
TORRENT_TEST(hash_job_dispatched_v2) { test_hash_job_dispatched_by_hasher(test_mode::v2); }
TORRENT_TEST(hash_job_dispatched_hybrid) { test_hash_job_dispatched_by_hasher(test_mode::v1 | test_mode::v2); }

TORRENT_TEST(hash_job_retry_incomplete_v1) { test_hash_job_retry_when_piece_incomplete(test_mode::v1); }
TORRENT_TEST(hash_job_retry_incomplete_v2) { test_hash_job_retry_when_piece_incomplete(test_mode::v2); }
TORRENT_TEST(hash_job_retry_incomplete_hybrid) { test_hash_job_retry_when_piece_incomplete(test_mode::v1 | test_mode::v2); }

TORRENT_TEST(flush_storage_during_hashing_v1)
	{ test_flush_storage_during_hashing(test_mode::v1); }
TORRENT_TEST(flush_storage_during_hashing_v2)
	{ test_flush_storage_during_hashing(test_mode::v2); }
TORRENT_TEST(flush_storage_during_hashing_hybrid)
	{ test_flush_storage_during_hashing(test_mode::v1 | test_mode::v2); }

	TORRENT_TEST(clear_piece_during_hashing_v1) { test_clear_piece_during_hashing(test_mode::v1); }
	TORRENT_TEST(clear_piece_during_hashing_hybrid)
	{
		test_clear_piece_during_hashing(test_mode::v1 | test_mode::v2);
	}

	TORRENT_TEST(clear_piece_flush_ends_during_hashing_v1)
	{
		test_clear_piece_flush_ends_during_hashing(test_mode::v1);
	}
	TORRENT_TEST(clear_piece_flush_ends_during_hashing_hybrid)
	{
		test_clear_piece_flush_ends_during_hashing(test_mode::v1 | test_mode::v2);
	}

	TORRENT_TEST(drop_held_alive_v1) { test_drop_held_alive_buffers(test_mode::v1); }
	TORRENT_TEST(drop_held_alive_v2) { test_drop_held_alive_buffers(test_mode::v2); }
	TORRENT_TEST(drop_held_alive_hybrid)
	{
		test_drop_held_alive_buffers(test_mode::v1 | test_mode::v2);
	}

	TORRENT_TEST(kick_hasher_keep_going_fills_hole_v1)
	{
		test_kick_hasher_keep_going_fills_hole(test_mode::v1);
	}
	TORRENT_TEST(kick_hasher_keep_going_fills_hole_hybrid)
	{
		test_kick_hasher_keep_going_fills_hole(test_mode::v1 | test_mode::v2);
	}

#endif // TORRENT_SIMULATE_SLOW_HASH
