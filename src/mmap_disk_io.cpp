/*

Copyright (c) 2007-2012, 2014-2022, Arvid Norberg
Copyright (c) 2016-2018, 2020-2021, Alden Torres
Copyright (c) 2016-2019, Steven Siloti
Copyright (c) 2018, Xiyue Deng
Copyright (c) 2018, gubatron
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE

#include "libtorrent/aux_/mmap_storage.hpp"
#include "libtorrent/aux_/ceil_div.hpp"
#include "libtorrent/mmap_disk_io.hpp"
#include "libtorrent/disk_buffer_holder.hpp"
#include "libtorrent/aux_/throw.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/error.hpp"
#include "libtorrent/aux_/disk_buffer_pool.hpp"
#include "libtorrent/aux_/mmap_disk_job.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/aux_/debug.hpp"
#include "libtorrent/units.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/platform_util.hpp" // for set_thread_name
#include "libtorrent/aux_/disk_job_pool.hpp"
#include "libtorrent/aux_/disk_io_thread_pool.hpp"
#include "libtorrent/aux_/disk_tick_thread.hpp"
#include "libtorrent/aux_/store_buffer.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/aux_/alloca.hpp"
#include "libtorrent/aux_/array.hpp"
#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/aux_/numeric_cast.hpp"
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/aux_/file_view_pool.hpp"
#include "libtorrent/aux_/storage_array.hpp"
#include "libtorrent/aux_/disk_completed_queue.hpp"

#ifdef TORRENT_WINDOWS
#include "signal_error_code.hpp"
#include <system_error>
#endif

#ifdef _WIN32
#include "libtorrent/aux_/windows.hpp"
#include "libtorrent/aux_/win_util.hpp"
#endif

#include <functional>

#include "libtorrent/aux_/debug_disk_thread.hpp"

namespace libtorrent {
namespace {

	aux::open_mode_t file_mode_for_job(aux::mmap_disk_job* j)
	{
		aux::open_mode_t ret = aux::open_mode::read_only;
		if (j->flags & disk_interface::sequential_access) ret |= aux::open_mode::sequential_access;
		return ret;
	}

#if TORRENT_USE_ASSERTS
	bool valid_flags(disk_job_flags_t const flags)
	{
		return (flags
				   & ~(disk_interface::force_copy | disk_interface::sequential_access
					   | disk_interface::volatile_read | disk_interface::v1_hash
					   | disk_interface::flush_piece | disk_interface::new_piece_hint))
			== disk_job_flags_t{};
	}
#endif
} // anonymous namespace

// this is a singleton consisting of the thread and a queue
// of disk io jobs
struct TORRENT_EXTRA_EXPORT mmap_disk_io final
	: disk_interface
{
	mmap_disk_io(io_context& ios, settings_interface const&, counters& cnt);
#if TORRENT_USE_ASSERTS
	~mmap_disk_io() override;
#endif

	void settings_updated() override;
	storage_holder new_torrent(storage_params const& params
		, std::shared_ptr<void> const& owner) override;
	void remove_torrent(storage_index_t) override;

	void abort(bool wait) override;

	void async_read(storage_index_t storage,
		peer_request const& r,
		std::function<void(disk_buffer_holder, storage_error const&)> handler,
		disk_job_flags_t flags = {},
		read_ahead_hint read_ahead = {}) override;
	bool async_write(storage_index_t storage, peer_request const& r
		, char const* buf, std::shared_ptr<disk_observer> o
		, std::function<void(storage_error const&)> handler
		, disk_job_flags_t flags = {}) override;
	void async_hash(storage_index_t storage, piece_index_t piece, span<sha256_hash> v2
		, disk_job_flags_t flags
		, std::function<void(piece_index_t, sha1_hash const&, storage_error const&)> handler) override;
	void async_hash2(storage_index_t storage, piece_index_t piece, int offset, disk_job_flags_t flags
		, std::function<void(piece_index_t, sha256_hash const&, storage_error const&)> handler) override;
	void async_move_storage(storage_index_t storage, std::string p, move_flags_t flags
		, std::function<void(status_t, std::string const&, storage_error const&)> handler) override;
	void async_release_files(storage_index_t storage
		, std::function<void()> handler = std::function<void()>()) override;
	void async_delete_files(storage_index_t storage, remove_flags_t options
		, std::function<void(storage_error const&)> handler) override;
	void async_check_files(storage_index_t storage,
		add_torrent_params const* resume_data,
		aux::vector<std::string, file_index_t> links,
		std::function<void(status_t, storage_error const&, typed_bitfield<piece_index_t>)> handler)
		override;
	void async_rename_file(storage_index_t storage, file_index_t index, std::string name
		, std::function<void(std::string const&, file_index_t, storage_error const&)> handler) override;
	void async_stop_torrent(storage_index_t storage
		, std::function<void()> handler) override;
	void async_set_file_priority(storage_index_t storage
		, aux::vector<download_priority_t, file_index_t> prio
		, std::function<void(storage_error const&
			, aux::vector<download_priority_t, file_index_t>)> handler) override;

	void async_clear_piece(storage_index_t storage, piece_index_t index
		, std::function<void(piece_index_t)> handler) override;

	void update_stats_counters(counters& c) const override;

	std::vector<open_file_state> get_status(storage_index_t) const override;

	// this submits all queued up jobs to the thread
	void submit_jobs() override;

	status_t do_job(aux::job::partial_read& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::read& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::write& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::hash& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::hash2& a, aux::mmap_disk_job* j);

	status_t do_job(aux::job::move_storage& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::release_files& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::delete_files& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::check_fastresume& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::rename_file& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::stop_torrent& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::file_priority& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::clear_piece& a, aux::mmap_disk_job* j);
	status_t do_job(aux::job::willneed& a, aux::mmap_disk_job* j);

private:

	void thread_fun(aux::disk_io_thread_pool& pool
		, executor_work_guard<io_context::executor_type> work);

	void add_completed_jobs(jobqueue_t jobs);
	void add_completed_jobs_impl(jobqueue_t jobs, jobqueue_t& completed);

	void perform_job(aux::mmap_disk_job* j, jobqueue_t& completed_jobs);

	// this queues up another job to be submitted
	void add_job(aux::mmap_disk_job* j, bool user_add = true);
	void add_fence_job(aux::mmap_disk_job* j, bool user_add = true);

	void execute_job(aux::mmap_disk_job* j);
	void immediate_execute();
	void abort_jobs();
	void abort_hash_jobs(std::shared_ptr<aux::mmap_storage> const& st);

	// returns the maximum number of threads
	// the actual number of threads may be less
	int num_threads() const;
	aux::disk_io_thread_pool& pool_for_job(aux::mmap_disk_job* j);

	// set to true once we start shutting down. Guarded by m_job_mutex: it's
	// written, and read by the disk threads, under the mutex. The lock-free
	// reads (in add_job(), add_fence_job() and the destructor) only run on the
	// network thread (the only writer's thread) or after the disk threads have
	// exited, so they don't race with the write.
	bool m_abort = false;

	// this is a counter of how many threads are currently running.
	// it's used to identify the last thread still running while
	// shutting down. This last thread is responsible for cleanup
	// must hold the job mutex to access
	int m_num_running_threads = 0;

	// std::mutex to protect the m_generic_threads and m_hash_threads lists
	mutable std::mutex m_job_mutex;

	// every write job is inserted into this map while it is in the job queue.
	// It is removed after the write completes. This will let subsequent reads
	// pull the buffers straight out of the queue instead of having to
	// synchronize with the writing thread(s)
	aux::store_buffer m_store_buffer;

	settings_interface const& m_settings;

	// LRU cache of open files
	aux::file_view_pool m_file_pool;

	aux::disk_job_pool<aux::mmap_disk_job> m_job_pool;

	// disk cache
	// this backend calls expire_buffers(), which allows for a larger cache
	aux::disk_buffer_pool m_buffer_pool{1024};

	counters& m_stats_counters;

	// this is the main thread io_context. Callbacks are
	// posted on this in order to have them execute in
	// the main thread.
	io_context& m_ios;

	aux::disk_completed_queue m_completed_jobs;

	aux::storage_array<aux::mmap_storage> m_torrents;

	// declared after the file pool and the storages it ticks, so it's
	// stopped before they are destroyed
	aux::disk_tick_thread m_tick;

	std::atomic_flag m_jobs_aborted = ATOMIC_FLAG_INIT;

	// most jobs are posted to m_generic_threads
	// but hash jobs are posted to m_hash_threads if it
	// has a non-zero maximum thread count
	aux::disk_io_thread_pool m_generic_threads;
	aux::disk_io_thread_pool m_hash_threads;

#if TORRENT_USE_ASSERTS
	int m_magic = 0x1337;
#endif
};

TORRENT_EXPORT std::unique_ptr<disk_interface> mmap_disk_io_constructor(
	io_context& ios, settings_interface const& sett, counters& cnt)
{
	return std::make_unique<mmap_disk_io>(ios, sett, cnt);
}

// ------- mmap_disk_io ------

	// for _1 and _2
	using namespace std::placeholders;
	using namespace std::chrono_literals;

	mmap_disk_io::mmap_disk_io(io_context& ios, settings_interface const& sett, counters& cnt)
		: m_store_buffer(ios)
		, m_settings(sett)
		, m_file_pool(sett.get_int(settings_pack::file_pool_size))
		, m_stats_counters(cnt)
		, m_ios(ios)
		, m_completed_jobs(
			  [&](aux::disk_job** j, int const n) {
				  m_job_pool.free_jobs(reinterpret_cast<aux::mmap_disk_job**>(j), n);
			  },
			  cnt)
		, m_tick(ios)
		, m_generic_threads(std::bind(&mmap_disk_io::thread_fun, this, _1, _2), ios)
		, m_hash_threads(std::bind(&mmap_disk_io::thread_fun, this, _1, _2), ios)
	{
		settings_updated();

		m_tick.add([this](aux::steady_clock::time_point const now) {
			seconds const interval(m_settings.get_int(settings_pack::close_file_interval));
			// check again in a minute, in case the setting changed
			if (interval <= 0s)
				return now + 1min;
			m_file_pool.close_oldest();
			return now + interval;
		});

		m_tick.add([this](aux::steady_clock::time_point const now) {
			m_buffer_pool.expire_buffers();
			return now + aux::disk_buffer_pool::expire_interval;
		});
	}

	std::vector<open_file_state> mmap_disk_io::get_status(storage_index_t const st) const
	{
		return m_file_pool.get_status(st);
	}

	storage_holder mmap_disk_io::new_torrent(storage_params const& params
		, std::shared_ptr<void> const& owner)
	{
		TORRENT_ASSERT(params.files.is_valid());

		auto storage = std::make_shared<aux::mmap_storage>(params, m_file_pool);
		storage->set_owner(owner);
		storage_index_t const idx = m_torrents.add(std::move(storage));
		return {idx, *this};
	}

	void mmap_disk_io::remove_torrent(storage_index_t const idx)
	{
		// the torrent is stopped by now, and the stop fence waited for all
		// writes to complete
		TORRENT_ASSERT(!m_store_buffer.has_storage(idx));
#if TORRENT_USE_ASSERTS
		if (auto const st = m_torrents.find(idx))
		{
			TORRENT_ASSERT(st->num_outstanding_jobs() == 0);
			TORRENT_ASSERT(!st->has_fence());
		}
#endif
		m_torrents.remove(idx);
	}

#if TORRENT_USE_ASSERTS
	mmap_disk_io::~mmap_disk_io()
	{
		DLOG("destructing mmap_disk_io\n");
		TORRENT_ASSERT(m_magic == 0x1337);
		m_magic = 0xdead;

		// abort should have been triggered
		TORRENT_ASSERT(m_abort);

		// there are not supposed to be any writes in-flight by now
		TORRENT_ASSERT(m_store_buffer.size() == 0);

		// all torrents are supposed to have been removed by now
		TORRENT_ASSERT(m_torrents.empty());
	}
#endif

	void mmap_disk_io::abort(bool const wait)
	{
		DLOG("mmap_disk_io::abort: (wait: %d)\n", int(wait));

		// first make sure queued jobs have been submitted
		// otherwise the queue may not get processed
		submit_jobs();

		// abuse the job mutex to make setting m_abort and checking the thread count atomic
		// see also the comment in thread_fun
		std::unique_lock<std::mutex> l(m_job_mutex);
		if (m_abort) return;
		m_abort = true;
		bool const no_threads = m_generic_threads.num_threads() == 0
			&& m_hash_threads.num_threads() == 0;
		// abort outstanding jobs belonging to this torrent

		DLOG("aborting hash jobs\n");
		m_hash_threads.visit_jobs([](aux::disk_job* j) { j->state |= aux::disk_job::aborted; });
		l.unlock();

		// no maintenance once teardown has started. The destructor joins the
		// thread, so a non-waiting abort never blocks on in-flight maintenance
		if (wait)
			m_tick.join();
		else
			m_tick.abort();

		// if there are no disk threads, we can't wait for the jobs here, because
		// we'd stall indefinitely
		if (no_threads)
		{
			abort_jobs();
		}

		DLOG("aborting thread pools\n");
		// even if there are no threads it doesn't hurt to abort the pools
		// it prevents threads from being started after an abort which is a good
		// defensive programming measure
		m_generic_threads.abort(wait);
		m_hash_threads.abort(wait);
	}

	void mmap_disk_io::settings_updated()
	{
		TORRENT_ASSERT(m_magic == 0x1337);
		m_store_buffer.set_max_size(m_settings.get_int(settings_pack::max_queued_disk_bytes) / default_block_size);
		m_file_pool.resize(m_settings.get_int(settings_pack::file_pool_size));

		int const num_threads = m_settings.get_int(settings_pack::aio_threads);
		int const num_hash_threads = m_settings.get_int(settings_pack::hashing_threads);
		DLOG("set max threads(%d, %d)\n", num_threads, num_hash_threads);

		m_generic_threads.set_max_threads(num_threads);
		m_hash_threads.set_max_threads(num_hash_threads);
	}

	void mmap_disk_io::perform_job(aux::mmap_disk_job* j, jobqueue_t& completed_jobs)
	{
		TORRENT_ASSERT(j->next == nullptr);
		TORRENT_ASSERT(j->state & aux::disk_job::in_progress);
		TORRENT_ASSERT(j->storage);

#if DEBUG_DISK_THREAD
		{
			std::unique_lock<std::mutex> l(m_job_mutex);

			DLOG("perform_job job: %s outstanding: %d\n",
				print_job(*j).c_str(),
				j->storage->num_outstanding_jobs());
		}
#endif

		std::shared_ptr<aux::mmap_storage> storage = j->storage;

		m_stats_counters.inc_stats_counter(counters::num_running_disk_jobs, 1);

		// call disk function
		// TODO: in the future, propagate exceptions back to the handlers
		status_t ret{};
		try
		{
			ret = std::visit([this, j](auto& a) { return this->do_job(a, j); }, j->action);
		}
		catch (boost::system::system_error const& err)
		{
			ret = disk_status::fatal_disk_error;
			j->error.ec = err.code();
			j->error.operation = operation_t::exception;
		}
		catch (std::bad_alloc const&)
		{
			ret = disk_status::fatal_disk_error;
			j->error.ec = errors::no_memory;
			j->error.operation = operation_t::exception;
		}
		catch (std::exception const&)
		{
			ret = disk_status::fatal_disk_error;
			j->error.ec = boost::asio::error::fault;
			j->error.operation = operation_t::exception;
		}

		// note that -2 errors are OK
		TORRENT_ASSERT(!(ret & disk_status::fatal_disk_error)
			|| (j->error.ec && j->error.operation != operation_t::unknown));

		m_stats_counters.inc_stats_counter(counters::num_running_disk_jobs, -1);

		j->ret = ret;

		completed_jobs.push_back(j);
	}

	status_t mmap_disk_io::do_job(aux::job::partial_read& a, aux::mmap_disk_job* j)
	{
		TORRENT_ASSERT(a.buf);
		auto const start_time = aux::steady_clock::now();

		span<char> const b = {a.buf.data() + a.buffer_offset, a.buffer_size};

		int const ret = j->storage->read(
			m_settings, b, a.piece, a.offset, file_mode_for_job(j), j->flags, {}, j->error);

		TORRENT_ASSERT(ret >= 0 || j->error.ec);
		TORRENT_UNUSED(ret);

		if (!j->error.ec)
		{
			std::int64_t const read_time =
				total_microseconds(aux::steady_clock::now() - start_time);

			m_stats_counters.inc_stats_counter(counters::num_blocks_read);
			m_stats_counters.inc_stats_counter(counters::num_read_ops);
			m_stats_counters.inc_stats_counter(counters::disk_read_time, read_time);
			m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
		}
		return {};
	}

	status_t mmap_disk_io::do_job(aux::job::read& a, aux::mmap_disk_job* j)
	{
		a.buf = disk_buffer_holder(
			m_buffer_pool, m_buffer_pool.allocate_buffer("send buffer (cache miss)"), true);
		if (!a.buf)
		{
			j->error.ec = error::no_memory;
			j->error.operation = operation_t::alloc_cache_piece;
			return disk_status::fatal_disk_error;
		}

		auto const start_time = aux::steady_clock::now();

		aux::open_mode_t const file_mode = file_mode_for_job(j);
		span<char> const b = {a.buf.data(), a.buffer_size};

		int const ret = j->storage->read(
			m_settings, b, a.piece, a.offset, file_mode, j->flags, a.read_ahead, j->error);

		TORRENT_ASSERT(ret >= 0 || j->error.ec);
		TORRENT_UNUSED(ret);

		if (!j->error.ec)
		{
			std::int64_t const read_time =
				total_microseconds(aux::steady_clock::now() - start_time);

			m_stats_counters.inc_stats_counter(counters::num_blocks_read);
			m_stats_counters.inc_stats_counter(counters::num_read_ops);
			m_stats_counters.inc_stats_counter(counters::disk_read_time, read_time);
			m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
		}
		return {};
	}

	status_t mmap_disk_io::do_job(aux::job::write& a, aux::mmap_disk_job* j)
	{
		auto const start_time = aux::steady_clock::now();
		auto buffer = std::move(a.buf);

		span<char> const b = {buffer.data(), a.buffer_size};
		aux::open_mode_t const file_mode = file_mode_for_job(j);

		m_stats_counters.inc_stats_counter(counters::num_writing_threads, 1);

#if TORRENT_DEBUG_BUFFER_POOL
		buffer.rename("flushing");
#endif

		// the actual write operation
		int const ret = j->storage->write(m_settings, b
			, a.piece, a.offset, file_mode, j->flags, j->error);

		m_stats_counters.inc_stats_counter(counters::num_writing_threads, -1);

		if (!j->error.ec)
		{
			std::int64_t const write_time =
				total_microseconds(aux::steady_clock::now() - start_time);

			m_stats_counters.inc_stats_counter(counters::num_blocks_written);
			m_stats_counters.inc_stats_counter(counters::num_write_ops);
			m_stats_counters.inc_stats_counter(counters::disk_write_time, write_time);
			m_stats_counters.inc_stats_counter(counters::disk_job_time, write_time);
		}

		// for v2 / hybrid torrents the block is still in RAM; compute the
		// SHA-256 hash now and stash it on the storage so the later hash job
		// doesn't have to re-read the block from disk. v2 pieces don't span
		// file boundaries, so for hybrid torrents the block may extend past
		// the v2 piece end into v1 padding; hash only the v2 portion.
		if (!j->error.ec && ret == a.buffer_size && j->storage->v2()
			&& !j->storage->disable_hash_checks())
		{
			int const piece_size2 = j->storage->files().piece_size2(a.piece);
			if (a.offset < piece_size2)
			{
				int const blk = a.offset / default_block_size;
				int const v2_len = std::min(int(a.buffer_size), piece_size2 - a.offset);
				j->storage->store_precomputed_v2(a.piece, blk, hasher256(b.first(v2_len)).final());
			}
		}

		m_store_buffer.erase({j->storage->storage_index(), a.piece, a.offset});

		if (!j->storage->set_need_tick())
		{
			bool const queued = m_tick.schedule(aux::steady_clock::now() + 2min,
				[st = std::weak_ptr<aux::mmap_storage>(j->storage)] {
					if (auto s = st.lock())
						s->do_tick();
				});
			// if the tick can't be queued, flush right away instead
			if (!queued)
				j->storage->do_tick();
		}

		return ret != a.buffer_size
			? disk_status::fatal_disk_error : status_t{};
	}

	void mmap_disk_io::async_read(storage_index_t storage,
		peer_request const& r,
		std::function<void(disk_buffer_holder, storage_error const&)> handler,
		disk_job_flags_t const flags,
		read_ahead_hint const read_ahead)
	{
		TORRENT_ASSERT(valid_flags(flags));
		TORRENT_ASSERT(r.length <= default_block_size);
		TORRENT_ASSERT(r.length > 0);
		TORRENT_ASSERT(r.start >= 0);

		std::shared_ptr<aux::mmap_storage> st = m_torrents.find(storage);
		if (!st)
		{
			aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::read>(flags,
				nullptr,
				std::move(handler),
				disk_buffer_holder{},
				std::uint16_t(r.length),
				r.piece,
				r.start,
				read_ahead);
			m_completed_jobs.abort_job(m_ios, j);
			return;
		}
		TORRENT_ASSERT(r.start + r.length <= st->files().piece_size(r.piece));

		storage_error ec;
		if (r.length <= 0 || r.start < 0)
		{
			// this is an invalid read request.
			ec.ec = errors::invalid_request;
			ec.operation = operation_t::file_read;
			handler(disk_buffer_holder{}, ec);
			return;
		}

		// in case r.start is not aligned to a block, calculate that offset,
		// since that's how the store_buffer is indexed. block_offset is the
		// aligned offset to the first block this read touches. In the case the
		// request is aligned, it's the same as r.start
		int const block_offset = r.start - (r.start % default_block_size);
		// this is the offset into the block that we're reading from
		int const read_offset = r.start - block_offset;

		DLOG("async_read piece: %d block: %d (read-offset: %d)\n", static_cast<int>(r.piece)
			, block_offset / default_block_size, read_offset);

		disk_buffer_holder buffer;

		if (read_offset + r.length > default_block_size)
		{
			// This is an unaligned request spanning two blocks. One of the two
			// blocks may be in the store buffer, or neither.
			// If neither is in the store buffer, we can just issue a normal
			// read job for the unaligned request.

			aux::torrent_location const loc1{storage, r.piece, block_offset};
			aux::torrent_location const loc2{storage, r.piece, block_offset + default_block_size};
			std::ptrdiff_t const len1 = default_block_size - read_offset;

			TORRENT_ASSERT(r.length > len1);

			int const ret =
				m_store_buffer.get2(loc1, loc2, [&](char const* buf1, char const* buf2) {
					buffer = disk_buffer_holder(m_buffer_pool,
						m_buffer_pool.allocate_buffer("send buffer (cache hit)"),
						true);
					if (!buffer)
					{
						ec.ec = error::no_memory;
						ec.operation = operation_t::alloc_cache_piece;
						return 3;
					}

					if (buf1)
						std::memcpy(buffer.data(), buf1 + read_offset, std::size_t(len1));
					if (buf2)
						std::memcpy(buffer.data() + len1, buf2, std::size_t(r.length - len1));
					return (buf1 ? 2 : 0) | (buf2 ? 1 : 0);
				});

			if (ret == 3)
			{
				// both sides were found in the store buffer and the read request
				// was satisfied immediately
				handler(std::move(buffer), ec);
				return;
			}

			if (ret != 0)
			{
				TORRENT_ASSERT(ret == 1 || ret == 2);
				// only one side of the read request was found in the store
				// buffer, and we need to issue a partial read for the remaining
				// bytes
				aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::partial_read>(flags,
					st,
					std::move(handler),
					std::move(buffer),
					std::uint16_t((ret == 1) ? 0 : len1), // buffer_offset
					std::uint16_t((ret == 1) ? len1 : r.length - len1), // buffer_size
					r.piece,
					(ret == 1) ? r.start : block_offset + default_block_size // offset
				);
				add_job(j);
				return;
			}

			// if we couldn't find any block in the store buffer, just post it
			// as a normal read job
		}
		else
		{
			if (m_store_buffer.get({storage, r.piece, block_offset}, [&](char const* buf) {
					buffer = disk_buffer_holder(m_buffer_pool,
						m_buffer_pool.allocate_buffer("send buffer (cache hit)"),
						true);
					if (!buffer)
					{
						ec.ec = error::no_memory;
						ec.operation = operation_t::alloc_cache_piece;
						return;
					}

					std::memcpy(buffer.data(), buf + read_offset, std::size_t(r.length));
				}))
			{
				handler(std::move(buffer), ec);
				return;
			}
		}

		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::read>(flags,
			std::move(st),
			std::move(handler),
			disk_buffer_holder{},
			std::uint16_t(r.length), // buffer_size
			r.piece,
			r.start, // offset
			read_ahead);
		add_job(j);
	}

	bool mmap_disk_io::async_write(storage_index_t const storage, peer_request const& r
		, char const* buf, std::shared_ptr<disk_observer> o
		, std::function<void(storage_error const&)> handler
		, disk_job_flags_t const flags)
	{
		TORRENT_ASSERT(valid_flags(flags));
		disk_buffer_holder buffer(m_buffer_pool, m_buffer_pool.allocate_buffer("store buffer"));
		if (!buffer) aux::throw_ex<std::bad_alloc>();
		std::memcpy(buffer.data(), buf, aux::numeric_cast<std::size_t>(r.length));
		// the last block of a file in a v2 torrent is short, but a read may
		// extend into the pad space following it, which must read as zeros
		std::memset(buffer.data() + r.length,
			0,
			aux::numeric_cast<std::size_t>(default_block_size - r.length));

		TORRENT_ASSERT(r.start % default_block_size == 0);
		TORRENT_ASSERT(r.length <= default_block_size);
		std::shared_ptr<aux::mmap_storage> st = m_torrents.find(storage);
		TORRENT_ASSERT(!st || r.start + r.length <= st->files().piece_size(r.piece));

		auto data_ptr = buffer.data();

		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::write>(flags,
			std::move(st),
			std::move(handler),
			std::move(buffer),
			r.piece,
			r.start,
			std::uint16_t(r.length));

		if (!j->storage)
		{
			m_completed_jobs.abort_job(m_ios, j);
			return false;
		}

		bool const back_pressure = m_store_buffer.insert(
			{j->storage->storage_index(), r.piece, r.start}, data_ptr, std::move(o));
		add_job(j);
		return back_pressure;
	}

	void mmap_disk_io::async_hash(storage_index_t const storage
		, piece_index_t const piece, span<sha256_hash> const v2, disk_job_flags_t const flags
		, std::function<void(piece_index_t, sha1_hash const&, storage_error const&)> handler)
	{
		TORRENT_ASSERT(valid_flags(flags));
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::hash>(
			flags, m_torrents.find(storage), std::move(handler), piece, v2, sha1_hash{});
		add_job(j);
	}

	void mmap_disk_io::async_hash2(storage_index_t const storage
		, piece_index_t const piece, int const offset, disk_job_flags_t const flags
		, std::function<void(piece_index_t, sha256_hash const&, storage_error const&)> handler)
	{
		TORRENT_ASSERT(valid_flags(flags));
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::hash2>(
			flags, m_torrents.find(storage), std::move(handler), piece, offset, sha256_hash{});
		add_job(j);
	}

	void mmap_disk_io::async_move_storage(storage_index_t const storage
		, std::string p, move_flags_t const flags
		, std::function<void(status_t, std::string const&, storage_error const&)> handler)
	{
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::move_storage>({},
			m_torrents.find(storage),
			std::move(handler),
			std::move(p), // path
			flags);

		add_fence_job(j);
	}

	void mmap_disk_io::async_release_files(storage_index_t const storage
		, std::function<void()> handler)
	{
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::release_files>(
			{}, m_torrents.find(storage), std::move(handler));

		add_fence_job(j);
	}

	void mmap_disk_io::abort_hash_jobs(std::shared_ptr<aux::mmap_storage> const& st)
	{
		// abort outstanding hash jobs belonging to this torrent
		std::unique_lock<std::mutex> l(m_job_mutex);

		// hash jobs
		m_hash_threads.visit_jobs([&](aux::disk_job* gj)
		{
			auto* j = static_cast<aux::mmap_disk_job*>(gj);
			if (j->storage != st) return;
			// only cancel volatile-read jobs. This means only full checking
			// jobs. These jobs are likely to have a pretty deep queue and
			// really gain from being cancelled. They can also be restarted
			// easily.
			if (j->flags & disk_interface::volatile_read)
				j->state |= aux::disk_job::aborted;
		});
	}

	void mmap_disk_io::async_delete_files(storage_index_t const storage
		, remove_flags_t const options
		, std::function<void(storage_error const&)> handler)
	{
		auto st = m_torrents.find(storage);
		abort_hash_jobs(st);
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::delete_files>(
			{}, std::move(st), std::move(handler), options);
		add_fence_job(j);
	}

	void mmap_disk_io::async_check_files(storage_index_t const storage,
		add_torrent_params const* resume_data,
		aux::vector<std::string, file_index_t> links,
		std::function<void(status_t, storage_error const&, typed_bitfield<piece_index_t>)> handler)
	{
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::check_fastresume>({},
			m_torrents.find(storage),
			std::move(handler),
			std::move(links),
			resume_data,
			typed_bitfield<piece_index_t>{});

		add_fence_job(j);
	}

	void mmap_disk_io::async_rename_file(storage_index_t const storage
		, file_index_t const index, std::string name
		, std::function<void(std::string const&, file_index_t, storage_error const&)> handler)
	{
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::rename_file>(
			{}, m_torrents.find(storage), std::move(handler), index, std::move(name));
		add_fence_job(j);
	}

	void mmap_disk_io::async_stop_torrent(storage_index_t const storage
		, std::function<void()> handler)
	{
		auto st = m_torrents.find(storage);
		abort_hash_jobs(st);

		aux::mmap_disk_job* j =
			m_job_pool.allocate_job<aux::job::stop_torrent>({}, std::move(st), std::move(handler));
		add_fence_job(j);
	}

	void mmap_disk_io::async_set_file_priority(storage_index_t const storage
		, aux::vector<download_priority_t, file_index_t> prios
		, std::function<void(storage_error const&
			, aux::vector<download_priority_t, file_index_t>)> handler)
	{
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::file_priority>(
			{}, m_torrents.find(storage), std::move(handler), std::move(prios));

		add_fence_job(j);
	}

	void mmap_disk_io::async_clear_piece(storage_index_t const storage
		, piece_index_t const index, std::function<void(piece_index_t)> handler)
	{
		aux::mmap_disk_job* j = m_job_pool.allocate_job<aux::job::clear_piece>(
			{}, m_torrents.find(storage), std::move(handler), index);

		// regular jobs are not guaranteed to be executed in-order
		// since clear piece must guarantee that all write jobs that
		// have been issued finish before the clear piece job completes

		// TODO: this is potentially very expensive. One way to solve
		// it would be to have a fence for just this one piece.
		// but it hardly seems worth the complexity and cost just for the edge
		// case of receiving a corrupt piece

		// TODO: Perhaps the job queue could be traversed and all jobs for this
		// piece could be cancelled. If there are no threads currently writing
		// to this piece, we could skip the fence altogether
		add_fence_job(j);
	}

	status_t mmap_disk_io::do_job(aux::job::hash& a, aux::mmap_disk_job* j)
	{
		// we're not using a cache. This is the simple path
		// just read straight from the file
		TORRENT_ASSERT(m_magic == 0x1337);

		if (j->storage->disable_hash_checks())
			return status_t{};

		bool const v1 = bool(j->flags & disk_interface::v1_hash);
		bool const v2 = !a.block_hashes.empty();

		int const piece_size = v1 ? j->storage->files().piece_size(a.piece) : 0;
		int const piece_size2 = v2 ? j->storage->files().piece_size2(a.piece) : 0;
		int const blocks_in_piece = v1 ? aux::ceil_div(piece_size, default_block_size) : 0;
		int const blocks_in_piece2 = v2 ? j->storage->files().blocks_in_piece2(a.piece) : 0;
		aux::open_mode_t const file_mode = file_mode_for_job(j);

		TORRENT_ASSERT(!v2 || int(a.block_hashes.size()) >= blocks_in_piece2);
		TORRENT_ASSERT(v1 || v2);

		// consume SHA-256 hashes computed inline during do_job(write); for any
		// block where we don't have one (an all-zero entry), fall through to the
		// existing path
		aux::vector<sha256_hash> const pc =
			v2 ? j->storage->take_precomputed_v2(a.piece) : aux::vector<sha256_hash>{};

		hasher h;
		int ret = 0;
		int offset = 0;
		int const blocks_to_read = std::max(blocks_in_piece, blocks_in_piece2);
		auto const start_time = aux::steady_clock::now();
		hasher256 h2;
		for (int i = 0; i < blocks_to_read; ++i)
		{
			bool const v2_block = i < blocks_in_piece2;

			DLOG("do_hash: reading (piece: %d block: %d)\n", int(a.piece), i);

			std::ptrdiff_t const len = v1 ? std::min(default_block_size, piece_size - offset) : 0;
			std::ptrdiff_t const len2 = v2_block ? std::min(default_block_size, piece_size2 - offset) : 0;

			bool const have_precomputed_v2 =
				v2_block && i < int(pc.size()) && !pc[i].is_all_zeros();

			h2.reset();

			if (have_precomputed_v2 && !v1)
			{
				// pure v2 fast path: no I/O, no SHA-256 work
				a.block_hashes[i] = pc[i];
				ret = int(len2);
				offset += default_block_size;
				continue;
			}

			// for hybrid with a precomputed v2 hash, we still need bytes for
			// the v1 SHA-1 piece hash, but we can skip h2.update() and the
			// hash2() fallback
			bool const need_v2_io = v2_block && !have_precomputed_v2;

			if (!m_store_buffer.get({ j->storage->storage_index(), a.piece, offset }
				, [&](char const* buf)
				{
					if (v1)
					{
						h.update({ buf, len });
						ret = int(len);
					}
					if (need_v2_io)
					{
						h2.update({ buf, len2 });
						ret = int(len2);
					}
				}))
			{
				if (v1)
				{
					// if we will call hash2() in a bit, don't trigger a flush
					// just yet, let hash2() do it
					auto const flags =
						need_v2_io ? (j->flags & ~disk_interface::flush_piece) : j->flags;
					j->error.ec.clear();
					ret = j->storage->hash(m_settings, h, len, a.piece, offset
						, file_mode, flags, j->error);
					if (ret < 0) break;
				}
				if (need_v2_io)
				{
					j->error.ec.clear();
					ret = j->storage->hash2(m_settings, h2, len2, a.piece, offset
						, file_mode, j->flags, j->error);
					if (ret < 0) break;
				}

				if (!j->error.ec)
				{
					m_stats_counters.inc_stats_counter(counters::num_read_back);
					m_stats_counters.inc_stats_counter(counters::num_blocks_read);
					m_stats_counters.inc_stats_counter(counters::num_read_ops);
				}
			}

			if (v2_block) a.block_hashes[i] = have_precomputed_v2 ? pc[i] : h2.final();

			if (ret <= 0) break;

			offset += default_block_size;
		}

		if (!j->error.ec)
		{
			std::int64_t const read_time =
				total_microseconds(aux::steady_clock::now() - start_time);
			m_stats_counters.inc_stats_counter(counters::disk_hash_time, read_time);
			m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
		}

		if (v1)
			a.piece_hash = h.final();
		return ret >= 0 ? status_t{} : disk_status::fatal_disk_error;
	}

	status_t mmap_disk_io::do_job(aux::job::hash2& a, aux::mmap_disk_job* j)
	{
		TORRENT_ASSERT(m_magic == 0x1337);

		int const piece_size = j->storage->files().piece_size2(a.piece);
		aux::open_mode_t const file_mode = file_mode_for_job(j);

		hasher256 h;
		int ret = 0;

		DLOG("do_hash2: reading (piece: %d offset: %d)\n", int(a.piece), int(a.offset));

		auto const start_time = aux::steady_clock::now();

		TORRENT_ASSERT(piece_size > a.offset);
		std::ptrdiff_t const len = std::min(default_block_size, piece_size - a.offset);

		// fast path: SHA-256 was computed inline during the write job
		{
			int const blk = a.offset / default_block_size;
			if (auto pre = j->storage->take_precomputed_v2_block(a.piece, blk))
			{
				a.piece_hash2 = *pre;
				std::int64_t const read_time =
					total_microseconds(aux::steady_clock::now() - start_time);
				m_stats_counters.inc_stats_counter(counters::disk_hash_time, read_time);
				m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
				return {};
			}
		}

		if (!m_store_buffer.get({ j->storage->storage_index(), a.piece, a.offset }
			, [&](char const* buf)
		{
			h.update({ buf, len });
			ret = int(len);
		}))
		{
			ret = j->storage->hash2(m_settings, h, len, a.piece, a.offset
				, file_mode, j->flags, j->error);
			if (ret < 0) return disk_status::fatal_disk_error;
			if (!j->error.ec)
			{
				m_stats_counters.inc_stats_counter(counters::num_read_back);
				m_stats_counters.inc_stats_counter(counters::num_blocks_read);
				m_stats_counters.inc_stats_counter(counters::num_read_ops);
			}
		}

		if (!j->error.ec)
		{
			std::int64_t const read_time =
				total_microseconds(aux::steady_clock::now() - start_time);

			m_stats_counters.inc_stats_counter(counters::disk_hash_time, read_time);
			m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
		}

		a.piece_hash2 = h.final();
		return ret >= 0 ? status_t{} : disk_status::fatal_disk_error;
	}

	status_t mmap_disk_io::do_job(aux::job::move_storage& a, aux::mmap_disk_job* j)
	{
		// if this assert fails, something's wrong with the fence logic
		TORRENT_ASSERT(j->storage->num_outstanding_jobs() == 1);

		// if files have to be closed, that's the storage's responsibility
		auto const [ret, p] = j->storage->move_storage(std::move(a.path), a.move_flags, j->error);

		a.path = std::move(p);
		return ret;
	}

	status_t mmap_disk_io::do_job(aux::job::release_files&, aux::mmap_disk_job* j)
	{
		// if this assert fails, something's wrong with the fence logic
		TORRENT_ASSERT(j->storage->num_outstanding_jobs() == 1);
		j->storage->release_files(j->error);
		return j->error ? disk_status::fatal_disk_error : status_t{};
	}

	status_t mmap_disk_io::do_job(aux::job::delete_files& a, aux::mmap_disk_job* j)
	{
		TORRENT_ASSERT(a.flags);

		// if this assert fails, something's wrong with the fence logic
		TORRENT_ASSERT(j->storage->num_outstanding_jobs() == 1);
		j->storage->delete_files(a.flags, j->error);
		return j->error ? disk_status::fatal_disk_error : status_t{};
	}

	status_t mmap_disk_io::do_job(aux::job::check_fastresume& a, aux::mmap_disk_job* j)
	{
		// if this assert fails, something's wrong with the fence logic
		TORRENT_ASSERT(j->storage->num_outstanding_jobs() == 1);

		add_torrent_params const* rd = a.resume_data;
		add_torrent_params tmp;
		if (rd == nullptr) rd = &tmp;

		// check if the fastresume data is up to date
		// if it is, use it and return true. If it
		// isn't return false and the full check
		// will be run. If the links vector is non-empty, it has the same number
		// of elements as there are files. Each element is either empty or contains
		// the absolute path to a file identical to the corresponding file in this
		// torrent. The storage must create hard links (or copy) those files. If
		// any file does not exist or is inaccessible, the disk job must fail.

		TORRENT_ASSERT(j->storage->files().piece_length() > 0);

		// always initialize the storage
		auto ret_flag = j->storage->initialize(m_settings, j->error);
		if (j->error)
		{
			ret_flag |= disk_status::fatal_disk_error;
			return ret_flag;
		}

		// we must call verify_resume_data() unconditionally of the setting below, in
		// order to set up the links (if present)
		bool const verify_success = j->storage->verify_resume_data(*rd, a.links, j->error);

		// j->error may have been set at this point, by verify_resume_data()
		// it's important to not have it cleared out subsequent calls, as long
		// as they succeed.

		if (m_settings.get_bool(settings_pack::no_recheck_incomplete_resume))
			return ret_flag;

		status_t need_check{};
		if (!aux::contains_resume_data(*rd))
		{
			// if we don't have any resume data, we still may need to trigger a
			// full re-check, if there are *any* files.
			storage_error ignore;
			if (j->storage->has_any_file(ignore))
				need_check = disk_status::need_full_check;
		}
		else if (!verify_success)
		{
			need_check = disk_status::need_full_check;
		}

		// a partial have_pieces bitfield means the resume was interrupted
		// mid-check; torrent resumes the check from where it left off even
		// though verify_resume_data() succeeded
		if (verify_success && !rd->have_pieces.empty()
			&& rd->have_pieces.size() < j->storage->files().num_pieces())
			need_check |= disk_status::partial_check;

		// only worth the stat pass when we're actually about to hash-check
		// pieces; resume data we trust in full needs no hint here
		if (need_check & (disk_status::need_full_check | disk_status::partial_check))
			a.checked_pieces = j->storage->check_pieces();

		ret_flag |= need_check;
		return ret_flag;
	}

	status_t mmap_disk_io::do_job(aux::job::rename_file& a, aux::mmap_disk_job* j)
	{
		// if this assert fails, something's wrong with the fence logic
		TORRENT_ASSERT(j->storage->num_outstanding_jobs() == 1);

		// if files need to be closed, that's the storage's responsibility
		j->storage->rename_file(a.file_index, a.name, j->error);
		return j->error ? disk_status::fatal_disk_error : status_t{};
	}

	status_t mmap_disk_io::do_job(aux::job::stop_torrent&, aux::mmap_disk_job* j)
	{
		// if this assert fails, something's wrong with the fence logic
		TORRENT_ASSERT(j->storage->num_outstanding_jobs() == 1);
		j->storage->release_files(j->error);
		return j->error ? disk_status::fatal_disk_error : status_t{};
	}

	void mmap_disk_io::update_stats_counters(counters& c) const
	{
		// These are atomic_counts, so it's safe to access them from
		// a different thread
		std::unique_lock<std::mutex> jl(m_job_mutex);

		c.set_value(counters::num_read_jobs, m_job_pool.read_jobs_in_use());
		c.set_value(counters::num_write_jobs, m_job_pool.write_jobs_in_use());
		c.set_value(counters::num_jobs, m_job_pool.jobs_in_use());
		c.set_value(counters::queued_disk_jobs, m_generic_threads.queue_size()
			+ m_hash_threads.queue_size());

		jl.unlock();

		// gauges
		c.set_value(counters::disk_blocks_in_use, m_buffer_pool.in_use());

		std::int64_t hits;
		std::int64_t misses;
		std::int64_t stalls;
		std::int64_t races;
		std::int64_t num_files;
		std::tie(hits, misses, stalls, races, num_files) = m_file_pool.stats_counters();
		c.set_value(counters::file_pool_hits, hits);
		c.set_value(counters::file_pool_misses, misses);
		c.set_value(counters::file_pool_thread_stall, stalls);
		c.set_value(counters::file_pool_race, races);
		c.set_value(counters::file_pool_size, num_files);
		c.set_value(counters::back_pressure_time, m_store_buffer.blocked_time());
	}

	status_t mmap_disk_io::do_job(aux::job::file_priority& a, aux::mmap_disk_job* j)
	{
		j->storage->set_file_priority(m_settings
			, a.prio
			, j->error);
		return {};
	}

	// this job won't return until all outstanding jobs on this
	// piece are completed or cancelled and the buffers for it
	// have been evicted
	status_t mmap_disk_io::do_job(aux::job::clear_piece& a, aux::mmap_disk_job* j)
	{
		// by the time this is called the jobs for this storage have been
		// completed since this is a fence job; drop any precomputed block
		// hashes for the cleared piece so a re-download starts fresh
		j->storage->drop_precomputed_v2(a.piece);
		return {};
	}

	status_t mmap_disk_io::do_job(aux::job::willneed&, aux::mmap_disk_job*)
	{
		// mmap_disk_io never constructs a willneed job
		TORRENT_ASSERT_FAIL();
		return {};
	}

	void mmap_disk_io::add_fence_job(aux::mmap_disk_job* j, bool const user_add)
	{
		// if this happens, it means we started to shut down
		// the disk threads too early. We have to post all jobs
		// before the disk threads are shut down. A job without a storage was
		// posted for an index that does not refer to one
		if (m_abort || !j->storage)
		{
			m_completed_jobs.abort_job(m_ios, j);
			return;
		}

		DLOG("add_fence:job: %s (outstanding: %d)\n"
			, print_job(*j).c_str()
			, j->storage->num_outstanding_jobs());

		m_stats_counters.inc_stats_counter(aux::fenced_job_counter(j->get_type()));

		int ret = j->storage->raise_fence(j, m_stats_counters);
		if (ret == aux::disk_job_fence::fence_post_fence)
		{
			std::unique_lock<std::mutex> l(m_job_mutex);
			TORRENT_ASSERT(j->state & aux::disk_job::in_progress);
			m_generic_threads.push_back(j);
			l.unlock();

			if (m_generic_threads.max_threads() == 0 && user_add) immediate_execute();

			return;
		}

		if (num_threads() == 0 && user_add)
			immediate_execute();
	}

	void mmap_disk_io::add_job(aux::mmap_disk_job* j, bool const user_add)
	{
		TORRENT_ASSERT(m_magic == 0x1337);

		TORRENT_ASSERT(!j->storage || j->storage->files().is_valid());
		TORRENT_ASSERT(j->next == nullptr);

#if TORRENT_DISK_LATENCY_STATS
		// stamp the job on the network thread, where add_job runs. The matching
		// measurement happens when the completion handler runs (also on the
		// network thread), so the latency includes both disk queues.
		j->start_time = aux::steady_clock::now();
#endif
		// if this happens, it means we started to shut down
		// the disk threads too early. We have to post all jobs
		// before the disk threads are shut down. A job without a storage was
		// posted for an index that does not refer to one
		if (m_abort || !j->storage)
		{
			m_completed_jobs.abort_job(m_ios, j);
			return;
		}

		TORRENT_ASSERT(!(j->state & aux::disk_job::in_progress));

		DLOG("add_job: %s (outstanding: %d)\n",
			print_job(*j).c_str(),
			j->storage->num_outstanding_jobs());

		// is the fence up for this storage?
		// jobs that are instantaneous are not affected by the fence, is_blocked()
		// will take ownership of the job and queue it up, in case the fence is up
		// if the fence flag is set, this job just raised the fence on the storage
		// and should be scheduled
		if (j->storage->is_blocked(j, m_stats_counters))
		{
			DLOG("blocked job: %s (torrent: %d total: %d)\n",
				print_job(*j).c_str(),
				j->storage->num_blocked(),
				int(m_stats_counters[counters::blocked_disk_jobs]));
			return;
		}

		std::unique_lock<std::mutex> l(m_job_mutex);

		TORRENT_ASSERT(j->state & aux::disk_job::in_progress);

		auto& q = pool_for_job(j);
		q.push_back(j);
		l.unlock();
		// if we literally have 0 disk threads, we have to execute the jobs
		// immediately. If add job is called internally by the mmap_disk_io,
		// we need to defer executing it. We only want the top level to loop
		// over the job queue (as is done below)
		if (pool_for_job(j).max_threads() == 0 && user_add)
			immediate_execute();
	}

	void mmap_disk_io::immediate_execute()
	{
		// Hash threads can lower fences and touch the generic queue while
		// there are no generic disk threads.
		for (;;)
		{
			std::unique_lock<std::mutex> l(m_job_mutex);
			if (m_generic_threads.empty()) return;
			auto* j = static_cast<aux::mmap_disk_job*>(m_generic_threads.pop_front());
			l.unlock();
			execute_job(j);
		}
	}

	void mmap_disk_io::submit_jobs()
	{
		std::unique_lock<std::mutex> l(m_job_mutex);
		m_generic_threads.submit_jobs();
		m_hash_threads.submit_jobs();
	}

	void mmap_disk_io::execute_job(aux::mmap_disk_job* j)
	{
		jobqueue_t completed_jobs;
		if (j->state & aux::disk_job::aborted)
		{
			j->ret = disk_status::fatal_disk_error;
			j->error = storage_error(boost::asio::error::operation_aborted);
			completed_jobs.push_back(j);
			add_completed_jobs(std::move(completed_jobs));
			return;
		}

		perform_job(j, completed_jobs);
		if (!completed_jobs.empty())
			add_completed_jobs(std::move(completed_jobs));
	}

	void mmap_disk_io::thread_fun(aux::disk_io_thread_pool& pool
		, executor_work_guard<io_context::executor_type> work)
	{
		// work is used to keep the io_context alive
		TORRENT_UNUSED(work);

		ADD_OUTSTANDING_ASYNC("mmap_disk_io::work");

		aux::set_thread_name(&pool == &m_hash_threads ? "lt-hash-thread" : "lt-disk-thread");

#ifdef _WIN32
		using SetThreadInformation_t = BOOL (WINAPI*)(HANDLE, THREAD_INFORMATION_CLASS, LPVOID, DWORD);
		auto SetThreadInformation =
			aux::get_library_procedure<aux::kernel32, SetThreadInformation_t>("SetThreadInformation");
		if (SetThreadInformation) {
			// MEMORY_PRIORITY_INFORMATION
			struct MPI {
				ULONG MemoryPriority;
			};
#ifndef MEMORY_PRIORITY_LOW
			ULONG const MEMORY_PRIORITY_LOW = 2;
#endif
			MPI info{MEMORY_PRIORITY_LOW};
			SetThreadInformation(GetCurrentThread(), ThreadMemoryPriority
				, &info, sizeof(info));
		}
#endif

		DLOG("started disk thread\n");

		std::unique_lock<std::mutex> l(m_job_mutex);

		++m_num_running_threads;
		m_stats_counters.inc_stats_counter(counters::num_running_threads, 1);

		for (;;)
		{
			auto const result = pool.wait_for_job(l);
			if (result == aux::wait_result::exit_thread) break;
			auto* const j = static_cast<aux::mmap_disk_job*>(pool.pop_front());
			l.unlock();

			TORRENT_ASSERT(j->state & aux::disk_job::in_progress);
			execute_job(j);

			l.lock();
		}

		// do cleanup in the last running thread
		// if we're not aborting, that means we just configured the thread pool to
		// not have any threads (i.e. perform all disk operations in the network
		// thread). In this case, the cleanup will happen in abort().

		int const threads_left = --m_num_running_threads;
		if (threads_left > 0 || !m_abort)
		{
			DLOG("exiting disk thread. num_threads: %d aborting: %d\n"
				, threads_left, int(m_abort));
			TORRENT_ASSERT(m_magic == 0x1337);
			m_stats_counters.inc_stats_counter(counters::num_running_threads, -1);
			COMPLETE_ASYNC("mmap_disk_io::work");
			return;
		}

		DLOG("last thread alive. (left: %d) cleaning up. (generic-jobs: %d hash-jobs: %d)\n"
			, threads_left
			, m_generic_threads.queue_size()
			, m_hash_threads.queue_size());

		// it is important to hold the job mutex while calling try_thread_exit()
		// and continue to hold it until checking m_abort above so that abort()
		// doesn't inadvertently trigger the code below when it thinks there are no
		// more disk I/O threads running
		l.unlock();

		// at this point, there are no queued jobs left. However, main
		// thread is still running and may still have peer_connections
		// that haven't fully destructed yet, reclaiming their references
		// to read blocks in the disk cache. We need to wait until all
		// references are removed from other threads before we can go
		// ahead with the cleanup.
		// This is not supposed to happen because the disk thread is now scheduled
		// for shut down after all peers have shut down (see
		// session_impl::abort_stage2()).

		DLOG("the last disk thread alive. cleaning up\n");

		abort_jobs();

		TORRENT_ASSERT(m_magic == 0x1337);
		m_stats_counters.inc_stats_counter(counters::num_running_threads, -1);
		COMPLETE_ASYNC("mmap_disk_io::work");
	}

	void mmap_disk_io::abort_jobs()
	{
		DLOG("mmap_disk_io::abort_jobs\n");

		TORRENT_ASSERT(m_magic == 0x1337);
		if (m_jobs_aborted.test_and_set()) return;

		// close all files. This may take a long
		// time on certain OSes (i.e. Mac OS)
		// that's why it's important to do this in
		// the disk thread in parallel with stopping
		// trackers.
		m_file_pool.release();
		TORRENT_ASSERT(m_magic == 0x1337);
	}

	int mmap_disk_io::num_threads() const
	{
		return m_generic_threads.max_threads() + m_hash_threads.max_threads();
	}

	aux::disk_io_thread_pool& mmap_disk_io::pool_for_job(aux::mmap_disk_job* j)
	{
		if (m_hash_threads.max_threads() > 0
			&& (j->get_type() == aux::job_action_t::hash
				|| j->get_type() == aux::job_action_t::hash2))
			return m_hash_threads;
		else
			return m_generic_threads;
	}

	void mmap_disk_io::add_completed_jobs(jobqueue_t jobs)
	{
		jobqueue_t completed = std::move(jobs);
		do
		{
			// when a job completes, it's possible for it to cause
			// a fence to be lowered, issuing the jobs queued up
			// behind the fence
			jobqueue_t new_jobs;
			add_completed_jobs_impl(std::move(completed), new_jobs);
			TORRENT_ASSERT(completed.empty());
			completed = std::move(new_jobs);
		} while (!completed.empty());
	}

	void mmap_disk_io::add_completed_jobs_impl(jobqueue_t jobs, jobqueue_t& completed)
	{
		jobqueue_t new_jobs;
		int ret = 0;
		for (auto i = jobs.iterate(); i.get(); i.next())
		{
			auto* j = static_cast<aux::mmap_disk_job*>(i.get());
			TORRENT_ASSERT(j->state & aux::disk_job::in_progress);

			if (j->state & aux::disk_job::fence)
			{
				m_stats_counters.inc_stats_counter(aux::fenced_job_counter(j->get_type()), -1);
			}

			ret += j->storage->job_complete(j, new_jobs);

			TORRENT_ASSERT(ret == new_jobs.size());
			TORRENT_ASSERT(!(j->state & aux::disk_job::in_progress));
#if TORRENT_USE_ASSERTS
			TORRENT_ASSERT(j->job_posted == false);
			j->job_posted = true;
#endif
		}

		if (ret)
		{
			DLOG("unblocked %d jobs (%d left)\n", ret
				, int(m_stats_counters[counters::blocked_disk_jobs]) - ret);
		}

		m_stats_counters.inc_stats_counter(counters::blocked_disk_jobs, -ret);
		TORRENT_ASSERT(int(m_stats_counters[counters::blocked_disk_jobs]) >= 0);

		jobqueue_t execute_now;
		// new_jobs holds jobs that were unblocked by a completing fence job.
		// Fence jobs only complete on the disk job loop (or via immediate
		// execution), where m_job_mutex is not held, so new_jobs being non-empty
		// implies the mutex is not already held by this thread and it is safe to
		// take it here.
		//
		// The m_abort check and the re-queue have to happen together under
		// m_job_mutex (the same mutex abort() holds when it sets m_abort), so the
		// decision is atomic with respect to the abort. Otherwise m_abort could
		// flip to true -- and the generic thread pool be torn down -- between the
		// check and the append, orphaning the jobs in the now-dead pool's queue
		// so their completion handlers never run. This happens when a job
		// completing on the hash thread pool (e.g. while checking a torrent)
		// unblocks a stop_torrent fence job that is then re-queued to the
		// generic pool.
		if (!new_jobs.empty())
		{
			std::lock_guard<std::mutex> l(m_job_mutex);
			if (m_abort)
			{
				while (!new_jobs.empty())
				{
					auto* j = static_cast<aux::mmap_disk_job*>(new_jobs.pop_front());
					TORRENT_ASSERT(j->state & aux::disk_job::in_progress);
					j->ret = disk_status::fatal_disk_error;
					j->error = storage_error(boost::asio::error::operation_aborted);
					completed.push_back(j);
				}
			}
			else
			{
				bool queue_generic = false;
				bool queue_hash = false;
				while (!new_jobs.empty())
				{
					auto* j = static_cast<aux::mmap_disk_job*>(new_jobs.pop_front());
					aux::disk_io_thread_pool& pool = pool_for_job(j);
					if (pool.max_threads() == 0)
					{
						execute_now.push_back(j);
						continue;
					}

					pool.push_back(j);
					if (&pool == &m_hash_threads)
						queue_hash = true;
					else
						queue_generic = true;
				}

				if (queue_generic) m_generic_threads.submit_jobs();
				if (queue_hash) m_hash_threads.submit_jobs();
			}
		}

		m_completed_jobs.append(m_ios, std::move(jobs));

		while (!execute_now.empty())
		{
			auto* j = static_cast<aux::mmap_disk_job*>(execute_now.pop_front());
			execute_job(j);
		}
	}
}

#endif // HAVE_MMAP || HAVE_MAP_VIEW_OF_FILE
