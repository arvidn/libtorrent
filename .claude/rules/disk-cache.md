---
paths:
  - "src/disk_cache*"
  - "src/pread_disk_io*"
  - "include/libtorrent/aux_/disk_cache*"
---

## Disk Cache (`pread_disk_io`)

The disk cache (`src/disk_cache.cpp`, `include/libtorrent/aux_/disk_cache.hpp`) is used exclusively by `pread_disk_io`. It is a write-back cache for incoming blocks, deferred until pieces are complete or memory pressure forces a flush.

**Data structures:**

- `disk_cache` — the cache itself; holds a `boost::multi_index_container` of `cached_piece_entry` objects, protected by a single `std::mutex`. The container has five indices: by `piece_location` (ordered), by `cheap_to_flush()` (ordered descending), by `force_flush_order()` (force-flush pieces first, then by piece index, so contiguous pieces are flushed in order without favoring one torrent), by `piece_location` (hashed, for fast lookup), and by `needs_hasher_kick()` (ordered descending).
- `cached_piece_entry` — one entry per in-flight piece. Contains an array of `cached_block_entry` (one per block), an optional `piece_hasher` (`ph`, v1 only), an optional `block_hashes` array (`sha256_hash[]`, v2 only), and the cursors/flags described below.
- `cached_block_entry::write_state` — `std::variant` with three mutually exclusive states:
  - `std::monostate` — no data present (the block has never been written, or its data has been fully released).
  - `disk_job*` — a pending write job is queued. The buffer is owned by the job; `take_write_job()` consumes the job during flushing.
  - `disk_buffer_ref` — the write has been flushed. The buffer may be non-null (`has_buf()`, "held alive" for future hashing) or null (already released). `is_flushed()` is true in either case and contributes to `flushed_cursor`.

**Cursors:**

- `hasher_cursor` — index of the first block not yet hashed (v1 SHA-1 only; hashing is always contiguous from block 0). Owned by the hashing thread while `hashing_flag` is set.
- `flushed_cursor` — index of the first block not yet confirmed flushed to disk. Updated under the mutex after each flush completes.
- `cheap_to_flush()` returns `hasher_cursor - flushed_cursor`: blocks that have been hashed but not yet flushed can be flushed without ever needing read-back.

**Flags on `cached_piece_entry`:**

Flags are stored in `cached_piece_flags flags` (a `bitfield_flag<uint8_t>` bitfield). The mutex must be held to read or modify flags; updates go through `view.modify()` (required by `boost::multi_index`). Once a flag is set, the owning thread may access the protected state **without the mutex**:

- `hashing_flag` — set under the mutex by the thread about to hash blocks. While set, that thread has exclusive access to `ph` (the v1 `piece_hasher`) and may advance `hasher_cursor`. No other thread may touch these. Cleared under the mutex when hashing is complete.
- `flushing_flag` — set under the mutex by the thread about to write blocks to disk. While set, that thread has exclusive access to the block buffers being flushed. No other thread will attempt to flush the same piece. Cleared under the mutex when flushing is complete.
- `force_flush_flag` — set when the piece has all blocks populated; prioritises this piece for flushing. Cleared once all blocks are flushed.
- `piece_hash_returned_flag` — set once the piece hash has been computed and returned to the BitTorrent engine. The hash job is also the only signal that a piece is complete: it is what allows `flush_to_disk` to evict the `cached_piece_entry`, and what gets a piece force-flushed when the v1 hasher could not reach the end on its own (pure-v2 pieces, or pieces partially on disk at startup). When `disable_hash_checks` is set the engine still posts the job; the setting is latched into the storage (and into `torrent`) when the storage is created, at add time or when metadata arrives for a magnet link, so a later change never applies to it. In that mode `insert_write` caches the piece as neither v1 nor v2, so nothing is hashed on write, and `do_job(hash)` runs `hash_piece()` with a no-op callback purely for that bookkeeping and returns zero hashes.
- `v1_hashes_flag` — set if this piece requires v1 SHA-1 hashing (`ph` is allocated).
- `v2_hashes_flag` — set if this piece requires v2 SHA-256 block hashing (`block_hashes` is allocated).
- `needs_hasher_kick_flag` — set when a block is inserted and the hasher thread should be woken; cleared when the hasher picks it up. Coalesces multiple insertions into one wakeup.
- `notify_flushed_flag` — set by a `flush_storage()` caller that is waiting on a piece another thread is mid-flush on; `flush_piece_impl`'s `scope_end` checks it and signals `m_flushing_cv`. Only a wakeup signal supporting a single waiter, not a pin — the waiter re-looks-up the piece after each wakeup because it may have been flushed, hashed, or evicted while it slept.

In both hashing and flushing cases, the lock is **released** for the duration of the actual I/O (hashing or `pwrite()`), then re-acquired to update cursors/flags and potentially free buffers.

**Deferred clear:** If `try_clear_piece()` is called while `flushing_flag` or `hashing_flag` is set, the clear job is stored in `cached_piece_entry::clear_piece` and executed by the owning thread once it clears its flag.

**The `async_hash` contract the cache relies on:**

`disk_interface::async_hash()` documents it (`include/libtorrent/disk_interface.hpp`): the engine issues `async_hash()` **at most once per piece between two fences** on the storage. Within that span a piece sees zero or more `async_write()`s followed by one `async_hash()`, and then nothing more for that piece until the next fence (normally `async_clear_piece()` after a hash failure). The only exception is a piece hashed with no writes since the last fence (checking files already on disk): once that hash has completed, the piece may be written and hashed again without a fence. While it is outstanding, nothing else is issued for the piece.

This contract is immutable. The cache does not defend against violations beyond `TORRENT_ASSERT`s (`try_hash_piece`, `hash_piece`, `insert`), and several parts are only memory-safe because of it:

- `take_precomputed_v2()` removes the v2 block hashes it returns. Under the contract, every block a hash job finds in the cache has its SHA-256 either in `m_precomputed_v2` or still pending in the v2 hash queue (`do_job(hash)` waits for it via `wait_for_v2_queue()`). So `hash_partial_piece` never reads a cached block's buffer below `hasher_cursor`; it reads such blocks only when they are not cached (null snapshot pointer, read from disk).
- `hashing_flag` pins only the buffers at or past `hasher_cursor` (see below). A second hash job on a cached piece would find no precomputed hashes and read every block below the cursor from buffers a concurrent flush may free -- a use-after-free.
- `hash_piece` leaves `hasher_cursor` at the end of the piece and sets `piece_hash_returned_flag`. `insert` asserts neither condition holds, since a write after the hash is a violation.
- A second hash job hung on a piece by `try_hash_piece` while `hash_piece` holds `hashing_flag` is never posted, and a hung `hash_job` is overwritten rather than queued.

The fences reset what matters: `async_clear_piece()` clears the piece's cached blocks and drops its precomputed v2 hashes; `async_check_files()` (`do_job(check_fastresume)`) flushes, removes all of the storage's pieces from the cache, and `initialize()` clears `m_precomputed_v2`. So a check job always starts on an empty cache, and a check hash of a piece that is not cached creates no `cached_piece_entry`, which is why the write-after-check exception is safe.

`async_hash2()` is outside this contract: it calls `take_precomputed_v2_block()`, which would make a later `async_hash()` of the same piece read that block's buffer below the cursor. The engine never calls it, and `disk_interface` documents it as deprecated.

**Held-alive buffers and the flush/hasher race:**

When `flush_piece_impl` flushes a block, it checks `needed_by_hasher = (hashing_flag && block_index >= hasher_cursor)`. If a hasher is mid-snapshot (the `kick_hasher` window between snapshot and re-lock), the pointer to the buffer is in `blocks_storage[]` and must stay live. In that case the block transitions to `disk_buffer_ref{buf}` (non-null), and `m_blocks` is *not* decremented. Otherwise the buffer is freed immediately and `m_blocks` is decremented.

`m_blocks` therefore counts both pending writes and held-alive buffers — both forms of memory pressure. `back_pressure` and `flush_request()` are driven off `m_blocks`.

The held-alive buffer is reclaimed when `kick_hasher` next advances the cursor past it (its cleanup loop frees blocks in `[old_cursor, new_cursor)` via `take_buf`). However, if v1 SHA-1 is blocked by a missing earlier block, the cursor cannot advance and the buffer stays held until either the missing block arrives or the piece is cleared. The "drop held-alive" flush pass (below) handles the case where no further inserts will arrive — without it, back-pressure can pin the cache above the low watermark indefinitely (the back-pressure observer is only notified once `m_blocks` drops to the low watermark, so the producer that tripped back-pressure would never be woken up). Note that v2 hashes for held-alive blocks are typically already in `block_hashes[]` (computed by the kick that triggered the keep-alive), so freeing the buffer only loses the v1 read-back optimization, not v2 hash work.

**Flush strategy (`flush_to_disk`), in order:**

1. Force-flush pass (`view`) — flush pieces with `force_flush` set (piece fully downloaded and hashed); ordered by `need_force_flush()`.
2. Cheap flush pass (`view2`) — flush blocks in the range `[flushed_cursor, hasher_cursor)` (already hashed, no future read-back needed); pieces ordered by `cheap_to_flush()` descending.
3. Drop held-alive pass (`view3`) — for each piece without `flushing_flag` or `hashing_flag`, free all blocks where `has_buf()` (held-alive `disk_buffer_ref{buf}`). No I/O — the data is already on disk. Done before the expensive pass because it's free; only skipped if the target is already met. Loses the v1 read-back optimization for these blocks; a subsequent `async_hash` will read them from disk.
4. Expensive flush pass (`view4`) — flush any dirty blocks even if they haven't been hashed yet, requiring a read-back later to complete the piece hash. Used only when the cache exceeds the high-water mark.

Passes 2-4 run only when `optimistic=false`. The optimistic flush at the top of each disk thread's loop runs only pass 1.

**`flush_storage()`:** Called as a fence job during torrent teardown (`release_files`, `delete_files`, etc.) to flush every cached piece of one storage to disk. For each piece it flushes any still-dirty blocks (completing their write jobs via `flush_piece_impl`). It does **not** free or erase the piece — eviction is left to `flush_to_disk`. Keeping the piece preserves its partial hash state and lets another thread erase it concurrently without racing the flush. If a piece is mid-flush on another thread (`flushing_flag` set), it sets `notify_flushed_flag`, waits on `m_flushing_cv`, and re-looks-up the piece on each wakeup (it may be flushed, hashed, or evicted while waiting); if it is gone, it moves on. A concurrent `flush_storage()` already waiting on a piece (`notify_flushed_flag` already set) is left to that waiter, since the flag supports only one waiter.

**Fences and the cache (`pread_disk_io`):** the general fence contract is in `.claude/rules/disk-io.md`; this is how `pread_disk_io` honours it with a write-back cache.

- **Writes during a fence are queued, not aborted.** `async_write` calls `is_blocked()`, which takes ownership of the job and parks it in the fence's blocked queue. When the fence lowers, `disk_job_fence::job_complete` calls the `repost` callback (still under the fence mutex) once per blocked job in posting order; `add_completed_jobs_impl` inserts each reposted write into the cache there, and serves reposted reads from the cache (a normal disk read would return stale data, since the superseding write is still buffered). Because the resume runs under the fence mutex, a job posted concurrently is ordered behind the whole backlog. Work that can re-enter the fence (hasher kick, flush, completions) is deferred to after the mutex is released.
- **`async_read` never consults the cache; `add_job` is the single funnel.** `async_read` only allocates a `job::read` (carrying the request verbatim, including an unaligned, block-spanning start) and hands it to `add_job`. `add_job` runs `is_blocked()` first, so a read posted while a fence is up is parked like any other job and cannot bypass the fence to serve stale data ahead of a queued write. The cache is consulted exactly once, by `prepare_read()`, and only after the job is past the fence gate: in `add_job` when the fence is down, or in the `repost` callback when the fence lowers. Both call `prepare_read()`; reposted jobs must **not** re-enter `is_blocked()` (a stacked fence still raises `m_has_fence`, so it would wrongly re-park them behind a later fence), which is why the consult is shared *after* the gate rather than by routing reposts back through `add_job`. `prepare_read()` mutates the job in place, so the single outstanding-job accounting `is_blocked()`/`job_complete()` set up is preserved.
- **Every write is counted; writes during a fence are queued, not aborted.** `async_write` always routes through `is_blocked()` (never a fast path around it), so the write counts as an outstanding job on the storage whether or not a fence is up -- a fence then waits for buffered writes and their in-flight flush, exactly like a read or hash (see `.claude/rules/disk-io.md`). With no fence up, `is_blocked()` marks the job in-progress and increments the count, and the write is inserted into the cache inline; it stays counted until it is flushed and completed (or aborted). With a fence up, `is_blocked()` instead takes ownership of the job and parks it in the fence's blocked queue. When the fence lowers, `disk_job_fence::job_complete` calls the `repost` callback (still under the fence mutex) once per blocked job in posting order; `add_completed_jobs_impl` inserts each reposted write into the cache there, and serves reposted reads from the cache (a normal disk read would return stale data, since the superseding write is still buffered). Because the resume runs under the fence mutex, a job posted concurrently is ordered behind the whole backlog. Work that can re-enter the fence (hasher kick, flush, completions) is deferred to after the mutex is released.
- **Reads racing the unblock.** `async_read`'s lock-free cache probe may run just before the backlog's writes land. `add_job` re-checks the cache once the fence is observed down, so a read is never dispatched to disk for a block whose write is sitting buffered.
- **Forward progress (`m_fence_flush`).** A fence waits for the storage's outstanding jobs (including buffered writes) to reach zero, but nothing else flushes a partial piece under the watermark — so a raised fence hands its storage to a generic thread to flush (`flush_fenced_storages`), draining the writes it is waiting on. `add_fence_job` does this when a fence is raised over outstanding work (`fence_post_none`).
- **Stacked fences.** When a fence lowers and reposts writes that sit ahead of a still-raised second fence, those partial-piece writes are now in the cache with no flush trigger. `add_completed_jobs_impl` detects a completed fence whose storage still `has_fence()` and re-arms `m_fence_flush` for it, so the next fence's wait can also make progress. (With no generic threads it flushes inline.)
- **Unaligned reads and `job::partial_read`.** A peer read request whose start is not block-aligned can span two blocks. `prepare_read()` probes both with `disk_cache::get2`: if both blocks are in the cache it serves the whole request; if neither is, the job stays a `job::read` and `do_job(read)` reads the whole span from disk; if exactly one block is in the cache, it copies that side into the buffer and rewrites the job in place into a `job::partial_read` whose `offset`/`buffer_size`/`buffer_offset` describe just the missing side. `do_job(partial_read)` then reads only that side from disk into the rest of the buffer. Because `prepare_read()` runs past the fence gate against the *current* cache, the cached side it copies is never stale, and a `partial_read` therefore reads only from disk and never re-consults the cache. `prepare_read()` is the only place `partial_read` jobs are created -- they are never posted directly.
