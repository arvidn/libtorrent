/*

Copyright (c) 2017, BitTorrent Inc.
Copyright (c) 2019-2021, Arvid Norberg
Copyright (c) 2019-2020, Steven Siloti
Copyright (c) 2020-2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/hash_picker.hpp"
#include "libtorrent/aux_/merkle.hpp"
#include "libtorrent/aux_/peer_connection.hpp"
#include "libtorrent/aux_/numeric_cast.hpp"
#include "libtorrent/piece_block.hpp"

// file_storage::file_first_piece_node() and file_first_block_node() are
// deprecated as public API but are still called internally here.
#include "libtorrent/aux_/disable_deprecation_warnings_push.hpp"

namespace libtorrent::aux
{
	namespace
	{
		time_duration const min_request_interval = seconds(3);
	}

/*
merkle tree for a file:

             ^            x
proof_layer  |    x                x
       ^      x       [****************]
       |    x   x   x   x    x   x   x   x
  base |   x x x x x x x x  x x x x x x x x  <- block hash layer, leaves
              ------->
              index
                      ----------------->
                      count
*/

bool validate_hash_request(hash_request const& hr, file_storage const& fs)
{
	// limit the size of the base layer to something reasonable
	// Blocks are requested for an entire piece so this limit
	// effectively caps the piece size we can handle. A limit of 8192
	// corresponds to a piece size of 128MB.

	if (hr.file < file_index_t{0}
		|| hr.file >= fs.end_file()
		|| hr.base < 0
		|| hr.index < 0
		|| hr.count <= 0
		|| hr.count > 8192
		|| hr.proof_layers < 0)
		return false;

	if (fs.pad_file_at(hr.file) || fs.file_size(hr.file) == 0) return false;

	int const num_leafs = merkle_num_leafs(fs.file_num_blocks(hr.file));
	int const num_layers = merkle_num_layers(num_leafs);

	if (hr.base >= num_layers) return false;

	// the number of hashes at the specified level
	int const level_size = num_leafs >> hr.base;

	// [index, index + count] must be within the number of nodes at the specified
	// level
	if (hr.index >= level_size || hr.index + hr.count > level_size)
		return false;

	if (hr.proof_layers >= num_layers - hr.base) return false;

	return true;
}

	hash_picker::hash_picker(file_storage const& files
		, aux::vector<aux::merkle_tree, file_index_t>& trees
		, aux::vector<download_priority_t, file_index_t> const* const file_priority)
		: m_files(files)
		, m_merkle_trees(trees)
		, m_file_priority(file_priority)
		, m_piece_layer(merkle_num_layers(files.piece_length() / default_block_size))
		, m_piece_tree_root_layer(m_piece_layer + merkle_num_layers(512))
	{
		m_piece_hash_requested.resize(trees.size());
		// m_merkle_trees is empty for a v1-only torrent, unlike m_files
		for (file_index_t f : m_merkle_trees.range())
		{
			if (m_files.pad_file_at(f)) continue;

			auto const& tree = m_merkle_trees[f];
			auto const v = tree.verified_leafs();

			if (m_files.file_size(f) <= m_files.piece_length())
				continue;

			m_piece_hash_requested[f].resize((m_files.file_num_pieces(f) + 511) / 512);

			int const piece_layer_idx = merkle_num_layers(
				merkle_num_leafs(m_files.file_num_blocks(f))) - m_piece_layer;
			int const piece_layer_start = merkle_layer_start(piece_layer_idx);

			// check for hashes we already have and flag entries in m_piece_hash_requested
			// so that we don't request them again
			for (int i = 0; i < int(m_piece_hash_requested[f].size()); ++i)
			{
				for (int j = i * 512;; ++j)
				{
					if (j == (i + 1) * 512 || j >= m_files.file_num_pieces(f))
					{
						m_piece_hash_requested[f][i].have = true;
						break;
					}
					if ((m_files.piece_length() == default_block_size && !v.get_bit(j))
						|| (m_files.piece_length() > default_block_size
							&& !tree.has_node(piece_layer_start + j)))
						break;
				}
			}
		}
	}

	hash_request hash_picker::pick_hashes(typed_bitfield<piece_index_t> const& pieces)
	{
		auto const now = aux::time_now();

		// this is for a future per-block request feature
#if 0
		if (!m_priority_block_requests.empty())
		{
			auto& req = m_priority_block_requests.front();
			node_index const nidx(req.file, m_files.file_first_block_node(req.file) + req.block);
			hash_request hash_req(req.file
				, 0
				, req.block
				, 2
				, layers_to_verify(nidx) + 1);
			req.num_requests++;
			std::sort(m_priority_block_requests.begin(), m_priority_block_requests.end());
			return hash_req;
		}
#endif

		if (!m_piece_block_requests.empty())
		{
			auto const req = std::find_if(m_piece_block_requests.begin(),
				m_piece_block_requests.end(),
				[now](piece_block_request const& e) {
					return e.last_request == min_time()
						|| now - e.last_request > min_request_interval;
				});
			if (req != m_piece_block_requests.end())
			{
				int const blocks_per_piece = m_files.piece_length() / default_block_size;

				// number of blocks from the start of the file
				int const first_block = static_cast<int>(req->piece) * blocks_per_piece;
				node_index const nidx(
					req->file, m_files.file_first_block_node(req->file) + first_block);
				hash_request hash_req(
					req->file, 0, first_block, blocks_per_piece, layers_to_verify(nidx));
				req->num_requests++;
				req->last_request = now;
				std::sort(m_piece_block_requests.begin(), m_piece_block_requests.end());
				return hash_req;
			}
		}

		for (auto const fidx : m_piece_hash_requested.range())
		{
			if (m_files.pad_file_at(fidx) || m_files.file_size(fidx) == 0) continue;
			if (skip_file(fidx))
				continue;

			int const file_first_piece = int(m_files.file_offset(fidx) / m_files.piece_length());
			int const num_layers = file_num_layers(fidx);
			int const piece_tree_root_layer = std::max(0, num_layers - m_piece_tree_root_layer);
			int const piece_tree_root_start = merkle_layer_start(piece_tree_root_layer);

			int i = -1;
			for (auto& r : m_piece_hash_requested[fidx])
			{
				++i;
				if (r.have ||
					(r.last_request != min_time()
					 && now - r.last_request < min_request_interval))
				{
					continue;
				}

				bool have = false;
				for (int p = i * 512; p < std::min<int>((i + 1) * 512, m_files.file_num_pieces(fidx)); ++p)
				{
					if (pieces[piece_index_t{file_first_piece + p}])
					{
						have = true;
						break;
					}
				}

				if (!have) continue;

				int const piece_tree_root = piece_tree_root_start + i;

				++r.num_requests;
				r.last_request = now;

				int const piece_tree_num_layers
					= num_layers - piece_tree_root_layer - m_piece_layer;

				return {fidx
					, m_piece_layer
					, i * 512
					, std::min(512, merkle_num_leafs(int(m_files.file_num_pieces(fidx) - i * 512)))
					, layers_to_verify({ fidx, piece_tree_root }) + piece_tree_num_layers};
			}
		}

		return {};
	}

	bool hash_picker::matches_piece_layer_request(hash_request const& req) const
	{
		int const unpadded_count =
			std::min(req.count, m_files.file_num_pieces(req.file) - req.index);
		return req.base == m_piece_layer && req.index % 512 == 0
			&& req.index < m_files.file_num_pieces(req.file)
			&& !m_piece_hash_requested[req.file].empty()
			&& (req.count == 512
				|| (req.count <= 512
					&& unpadded_count == m_files.file_num_pieces(req.file) - req.index));
	}

	bool hash_picker::matches_block_request(hash_request const& req) const
	{
		int const blocks_per_piece = m_files.piece_length() / default_block_size;
		return req.base == 0 && req.index % blocks_per_piece == 0
			&& req.index < m_files.file_num_blocks(req.file) && req.count == blocks_per_piece;
	}

	add_hashes_result hash_picker::add_hashes(hash_request const& req, span<sha256_hash const> hashes)
	{
		TORRENT_ASSERT(validate_hash_request(req, m_files));

		int const leaf_count = merkle_num_leafs(req.count);
		int const base_num_layers = merkle_num_layers(leaf_count);
		int const num_uncle_hashes = std::max(0, req.proof_layers - base_num_layers + 1);

		if (req.count + num_uncle_hashes != hashes.size())
			return add_hashes_result(false);

		int const blocks_per_piece = m_files.piece_length() / default_block_size;

		// m_piece_hash_requested/m_piece_block_requests below index by
		// req.index / 512 and req.index / blocks_per_piece, assuming the
		// request matches one of the two shapes checked here.
		bool const valid_piece_layer_request = matches_piece_layer_request(req);
		bool const valid_block_request = matches_block_request(req);

		if (!valid_piece_layer_request && !valid_block_request)
			return add_hashes_result(false);

		// the incoming list of hashes is really two separate lists, the lowest
		// layer of hashes we requested (typically the block- or piece layer).
		// There are req.count of those, then there are the uncle hashes
		// required to prove the correctness of the first hashes, to anchor the
		// new hashes in the existing tree
		auto const uncle_hashes = hashes.subspan(req.count);
		hashes = hashes.first(req.count);

		TORRENT_ASSERT(uncle_hashes.size() == num_uncle_hashes);

		int const base_layer_idx = file_num_layers(req.file) - req.base;

		if (base_layer_idx <= 0)
			return add_hashes_result(false);

		// drop hashes requested before the file was set to dont_download, so
		// they don't allocate its full tree
		if (skip_file(req.file))
			return add_hashes_result(true);

		auto& dst_tree = m_merkle_trees[req.file];
		int const dest_start_idx = merkle_to_flat_index(base_layer_idx, req.index);
		auto const file_piece_offset = m_files.piece_index_at_file(req.file) - piece_index_t{0};
		if (dst_tree.size() <= 0 || dest_start_idx >= int(dst_tree.size()))
			return add_hashes_result(false);

		auto results = dst_tree.add_hashes(dest_start_idx, file_piece_offset, hashes, uncle_hashes);

		if (!results)
			return add_hashes_result(false);

		add_hashes_result ret(true);
		ret.block_request = valid_block_request;
		ret.hash_failed = std::move(results->failed);
		ret.hash_passed = std::move(results->passed);

		// mark the resolved entries as "have" so we won't request them again.
		// dispatch on valid_piece_layer_request, not req.base, since both
		// request shapes have req.base == 0 when m_piece_layer == 0.
		if (valid_piece_layer_request)
		{
			// req.base == m_piece_layer implies the file's merkle tree has more
			// than m_piece_layer layers above its leaves, which is only true when
			// file_size > piece_length. That is exactly the condition under
			// which the constructor resizes m_piece_hash_requested[req.file],
			// so the vector is guaranteed to be non-empty here.
			// validate_hash_request() enforces this invariant for incoming requests.
			TORRENT_ASSERT(!m_piece_hash_requested[req.file].empty());
			for (int i = req.index; i < req.index + req.count; i += 512)
				m_piece_hash_requested[req.file][i / 512].have = true;
		}
		// stop re-requesting this piece's block hashes now that we have them;
		// entries are only ever removed here. This is independent of
		// valid_piece_layer_request because, when m_piece_layer == 0 (i.e.
		// blocks_per_piece == 1), the piece layer and the block layer are
		// the same layer and a single request can satisfy both at once.
		if (valid_block_request)
		{
			piece_block_request const resolved(
				req.file, piece_index_t::diff_type{req.index / blocks_per_piece});
			auto const it =
				std::find(m_piece_block_requests.begin(), m_piece_block_requests.end(), resolved);
			if (it != m_piece_block_requests.end())
				m_piece_block_requests.erase(it);
		}

		return ret;
	}

	void hash_picker::hashes_released(file_index_t const file)
	{
		auto const of_file = [file](piece_block_request const& r) { return r.file == file; };
		auto& reqs = m_piece_block_requests;
		reqs.erase(std::remove_if(reqs.begin(), reqs.end(), of_file), reqs.end());

		if (m_piece_hash_requested[file].empty()) return;
		int const piece_layer_idx = merkle_num_layers(
			merkle_num_leafs(m_files.file_num_blocks(file))) - m_piece_layer;
		if (m_merkle_trees[file].has_node(merkle_layer_start(piece_layer_idx))) return;
		for (auto& r : m_piece_hash_requested[file])
			r = piece_hash_request{};
	}

	bool hash_picker::skip_file(file_index_t const file) const
	{
		return m_file_priority && file < m_file_priority->end_index()
			&& (*m_file_priority)[file] == dont_download && !m_merkle_trees[file].is_full_tree();
	}

	// h must be the hash of data already written to disk; add_hashes() later
	// trusts it when reconciling against the network-proven hash
	set_block_hash_result hash_picker::set_block_hash(piece_index_t const piece
		, int const offset, sha256_hash const& h)
	{
		TORRENT_ASSERT(offset >= 0);
		auto const f = m_files.file_index_at_piece(piece);

		if (m_files.pad_file_at(f))
			return { set_block_hash_result::result::success, 0, 0 };

		auto& merkle_tree = m_merkle_trees[f];
		piece_index_t const file_first_piece = m_files.piece_index_at_file(f);
		std::int64_t const block_offset =
			torrent_byte_offset(piece, offset, m_files.piece_length()) - m_files.file_offset(f);
		int const block_index = aux::numeric_cast<int>(block_offset / default_block_size);

		if (h.is_all_zeros())
		{
			TORRENT_ASSERT_FAIL();
			return set_block_hash_result::block_hash_failed();
		}

		auto const [result, leafs_index, leafs_size] = merkle_tree.set_block(block_index, h);

		if (result == aux::merkle_tree::set_block_result::unknown)
			return set_block_hash_result::unknown();
		if (result == aux::merkle_tree::set_block_result::block_hash_failed)
			return set_block_hash_result::block_hash_failed();

		auto const status = (result == aux::merkle_tree::set_block_result::hash_failed)
			? set_block_hash_result::result::piece_hash_failed
			: set_block_hash_result::result::success;

		int const blocks_per_piece = m_files.piece_length() / default_block_size;

		return { status
			, int(leafs_index - static_cast<int>(piece - file_first_piece) * blocks_per_piece)
			, std::min(leafs_size, m_files.file_num_pieces(f) * blocks_per_piece - leafs_index) };
	}

	void hash_picker::hashes_rejected(hash_request const& req)
	{
		int const blocks_per_piece = m_files.piece_length() / default_block_size;

		// req may match both shapes below when blocks_per_piece == 1; resolve it
		// the same way pick_hashes() would, preferring the block-request queue.
		// The queue entry can already be gone if another copy of this request
		// was resolved by a different peer first, so clamp rather than assert.
		if (matches_block_request(req))
		{
			piece_block_request const resolved(
				req.file, piece_index_t::diff_type{req.index / blocks_per_piece});
			auto const it =
				std::find(m_piece_block_requests.begin(), m_piece_block_requests.end(), resolved);
			if (it != m_piece_block_requests.end())
			{
				it->last_request = min_time();
				it->num_requests = std::max(0, it->num_requests - 1);
				return;
			}
		}

		if (matches_piece_layer_request(req))
		{
			for (int i = req.index; i < req.index + req.count; i += 512)
			{
				auto& piece_req = m_piece_hash_requested[req.file][i / 512];
				piece_req.last_request = min_time();
				piece_req.num_requests = std::max(0, piece_req.num_requests - 1);
			}
		}

		// this is for a future per-block request feature
#if 0
		else if (req.base == 0)
		{
			priority_block_request block_req(req.file, req.index);
			auto const existing_req = std::find(
				m_priority_block_requests.begin()
				, m_priority_block_requests.end()
				, block_req);

			if (existing_req == m_priority_block_requests.end())
			{
				m_priority_block_requests.insert(m_priority_block_requests.begin()
					, priority_block_request(req.file, req.index));
			}
		}
#endif
	}

	void hash_picker::verify_block_hashes(piece_index_t const index)
	{
		file_index_t const fidx = m_files.file_index_at_piece(index);
		piece_index_t::diff_type const piece = index - m_files.piece_index_at_file(fidx);
		piece_block_request req(fidx, piece);

		if (std::find(m_piece_block_requests.begin(), m_piece_block_requests.end(), req)
			!= m_piece_block_requests.end())
			return; // already requested

		m_piece_block_requests.insert(m_piece_block_requests.begin(), req);
	}

	bool hash_picker::have_hash(piece_index_t const index) const
	{
		file_index_t const f = m_files.file_index_at_piece(index);
		if (m_files.file_size(f) <= m_files.piece_length()) return true;
		piece_index_t const file_first_piece(int(m_files.file_offset(f) / m_files.piece_length()));
		return m_merkle_trees[f].has_node(
			m_files.file_first_piece_node(f) + int(index - file_first_piece));
	}

	bool hash_picker::have_all(file_index_t const file) const
	{
		return m_merkle_trees[file].is_complete();
	}

	bool hash_picker::have_all() const
	{
		// m_merkle_trees is empty for a v1-only torrent, unlike m_files
		for (file_index_t f : m_merkle_trees.range())
			if (!have_all(f)) return false;
		return true;
	}

	bool hash_picker::piece_verified(piece_index_t const piece) const
	{
		file_index_t const f = m_files.file_index_at_piece(piece);
		piece_index_t const file_first_piece(int(m_files.file_offset(f) / m_files.piece_length()));
		int const block_offset = static_cast<int>(piece - file_first_piece) * (m_files.piece_length() / default_block_size);
		int const blocks_in_piece = m_files.blocks_in_piece2(piece);
		return m_merkle_trees[f].blocks_verified(block_offset, blocks_in_piece);
	}

	int hash_picker::layers_to_verify(node_index idx) const
	{
		// the root layer doesn't have a sibling so it should never
		// be requested as a proof layer
		// return -1 to signal to the caller that no proof is required
		// even for the first layer it is trying to verify
		if (idx.node == 0) return -1;

		int layers = 0;
		int const file_internal_layers = merkle_num_layers(merkle_num_leafs(m_files.file_num_pieces(idx.file))) - 1;
		auto const& tree = m_merkle_trees[idx.file];

		for (;;)
		{
			idx.node = merkle_get_parent(idx.node);
			if (tree.has_node(idx.node)) break;
			layers++;
			if (layers == file_internal_layers) return layers;
		}

		return layers;
	}

	int hash_picker::file_num_layers(file_index_t const idx) const
	{
		return merkle_num_layers(merkle_num_leafs(m_files.file_num_blocks(idx)));
	}
}
