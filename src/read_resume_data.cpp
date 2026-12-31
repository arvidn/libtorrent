/*

Copyright (c) 2015-2021, Arvid Norberg
Copyright (c) 2016-2018, 2020-2021, Alden Torres
Copyright (c) 2017, Pavel Pimenov
Copyright (c) 2017, Steven Siloti
Copyright (c) 2020, 2022, Vladimir Golovnev (glassez)
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <cstdint>
#include <algorithm>
#include <limits>
#include <climits> // for CHAR_BIT

#include "libtorrent/bdecode.hpp"
#include "libtorrent/read_resume_data.hpp"
#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/aux_/socket_io.hpp" // for read_*_endpoint()
#include "libtorrent/aux_/escape_string.hpp" // for maybe_url_encode
#include "libtorrent/aux_/parse_url.hpp" // for is_valid_tracker_url
#include "libtorrent/hasher.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/aux_/numeric_cast.hpp"
#include "libtorrent/aux_/string_util.hpp" // for parse_decimal
#include "libtorrent/aux_/resolve_duplicate_filenames.hpp"
#include "libtorrent/download_priority.hpp" // for default_priority
#include "libtorrent/path_sanitize_flags.hpp"

namespace libtorrent {

namespace {

	void apply_flag(torrent_flags_t& current_flags
		, bdecode_node const& n
		, char const* name
		, torrent_flags_t const flag)
	{
		if (n.dict_find_int_value(name, (flag & torrent_flags::default_flags) ? 1 : 0) == 0)
		{
			current_flags &= ~flag;
		}
		else
		{
			current_flags |= flag;
		}
	}

	// resume-data bitfields are stored as byte strings, 8 bits per byte. reject
	// a string whose bit count would exceed bit_limit, or overflow the signed
	// int bit-count that bitfield uses (multiplying a ~512 MiB bdecode string
	// by 8 is undefined and yields a negative size). a resume file large enough
	// to hit either was not written by libtorrent, so it's corrupt at best and
	// an attack at worst. fail the whole parse rather than silently truncate.
	bitfield bitfield_from_resume(
		string_view const str, std::int64_t const bit_limit, error_code& ec)
	{
		std::int64_t const cap = std::min(bit_limit, std::int64_t(std::numeric_limits<int>::max()));
		if (std::int64_t(str.size()) > cap / CHAR_BIT)
		{
			ec = errors::too_many_pieces_in_torrent;
			return {};
		}
		return {str.data(), int(str.size()) * CHAR_BIT};
	}

	// resume data predating "sanitize_flags" (libtorrent < 2.2) doesn't
	// record which ruleset was used to derive the on-disk file names.
	// "libtorrent-version" has been written unconditionally since 2017
	// though, so use it to tell libtorrent-2.0-vintage resume data (no
	// unicode-formatting-character filtering) apart from 2.1-vintage
	// (filtered), rather than guessing wrong for one of the two.
	path_sanitize_flags_t sanitize_flags_for_version(string_view const version)
	{
		auto const dot1 = version.find('.');
		if (dot1 == string_view::npos)
			return path_sanitize_flags::libtorrent_2_0;
		auto const dot2 = version.find('.', dot1 + 1);
		string_view const major_str = version.substr(0, dot1);
		string_view const minor_str = version.substr(dot1 + 1, dot2 - (dot1 + 1));

		auto const major = aux::parse_decimal(major_str);
		auto const minor = aux::parse_decimal(minor_str);
		if (!major || !minor)
			return path_sanitize_flags::libtorrent_2_0;

		return (*major > 2 || (*major == 2 && *minor >= 1)) ? path_sanitize_flags::libtorrent_2_1
															: path_sanitize_flags::libtorrent_2_0;
	}

} // anonyous namespace

	add_torrent_params read_resume_data(bdecode_node const& rd, error_code& ec
		, int const piece_limit)
	{
		add_torrent_params ret;
		if (rd.type() != bdecode_node::dict_t)
		{
			ec = errors::not_a_dictionary;
			return ret;
		}

		if (bdecode_node const alloc = rd.dict_find_string("allocation"))
		{
			ret.storage_mode = (alloc.string_value() == "allocate"
				|| alloc.string_value() == "full")
				? storage_mode_allocate : storage_mode_sparse;
		}

		if (rd.dict_find_string_value("file-format")
			!= "libtorrent resume file")
		{
			ec = errors::invalid_file_tag;
			return ret;
		}

		std::int64_t const file_version = rd.dict_find_int_value("file-version", 1);

		if (file_version != 1 && file_version != 2)
		{
			ec = errors::invalid_file_tag;
			return ret;
		}

		auto info_hash = rd.dict_find_string_value("info-hash");
		auto info_hash2 = rd.dict_find_string_value("info-hash2");
		if (info_hash.size() != std::size_t(sha1_hash::size())
			&& info_hash2.size() != std::size_t(sha256_hash::size()))
		{
			ec = errors::missing_info_hash;
			return ret;
		}

		ret.name = rd.dict_find_string_value("name");

		if (info_hash.size() == 20)
			ret.info_hashes.v1.assign(info_hash.data());
		if (info_hash2.size() == 32)
			ret.info_hashes.v2.assign(info_hash2.data());

		// time_t might be 32 bit if we're unlucky, but there isn't
		// much to do about it
		ret.creation_date = static_cast<std::time_t>(rd.dict_find_int_value("creation date", 0));
		ret.created_by = rd.dict_find_string_value("created by", "");
		ret.comment = rd.dict_find_string_value("comment", "");

		if (bdecode_node const n = rd.dict_find_int("sanitize_flags"))
		{
			ret.sanitize_flags = path_sanitize_flags_t(static_cast<std::uint32_t>(n.int_value()));
		}
		else
		{
			// a missing key means this resume data predates path-sanitizer
			// versioning; infer the ruleset in effect at the time from the
			// writer's recorded libtorrent version instead of assuming one.
			ret.sanitize_flags =
				sanitize_flags_for_version(rd.dict_find_string_value("libtorrent-version"));
		}

		bdecode_node const info = rd.dict_find_dict("info");
		if (info)
		{
			// verify the info-hash of the metadata stored in the resume file matches
			// the torrent we're loading
			info_hash_t const resume_ih(hasher(info.data_section()).final()
				, hasher256(info.data_section()).final());

			// if url is set, the info_hash is not actually the info-hash of the
			// torrent, but the hash of the URL, until we have the full torrent
			// only require the info-hash to match if we actually passed in one
			if ((!ret.info_hashes.has_v1() || resume_ih.v1 == ret.info_hashes.v1)
				&& (!ret.info_hashes.has_v2() || resume_ih.v2 == ret.info_hashes.v2))
			{
				error_code err;
				load_torrent_limits cfg{};
				cfg.max_pieces = piece_limit;
				cfg.sanitize_flags = ret.sanitize_flags;
				auto ti = std::make_shared<torrent_info>(info, err, cfg, from_info_section);

				// "mapped_files" may be missing the resolved duplicate filenames.
				// Where it has them, it overrides these when parsed below. This
				// is best effort, a torrent may have been loaded with a higher
				// max_duplicate_filenames, in which case "mapped_files" has to
				// be relied on
				if (!err && (cfg.sanitize_flags & path_sanitize_flags::deduplicate_per_directory))
				{
					error_code dup_err;
					ret.renamed_path_elements =
						aux::resolve_directory_duplicates(ti->layout(), cfg, dup_err);
					if (dup_err)
						ret.renamed_path_elements.clear();
				}
				else if (!err && (cfg.sanitize_flags & path_sanitize_flags::deduplicate_full_path))
				{
					error_code dup_err;
					ret.renamed_files =
						aux::resolve_duplicate_filenames(ti->layout(), cfg, dup_err);
					if (dup_err)
						ret.renamed_files.clear();
				}

				if (err)
				{
					ec = err;
				}
				else
				{
#if TORRENT_ABI_VERSION < 4
					ti->internal_set_creation_date(static_cast<std::time_t>(
						rd.dict_find_int_value("creation date", 0)));
					ti->internal_set_creator(rd.dict_find_string_value("created by", ""));
					ti->internal_set_comment(rd.dict_find_string_value("comment", ""));
#endif
					ret.ti = std::move(ti);
				}
			}
			else
			{
				ec = errors::mismatching_info_hash;
			}
		}

#if TORRENT_ABI_VERSION < 3
		ret.info_hash = ret.info_hashes.get_best();
#endif

		bdecode_node const trees = rd.dict_find_list("trees");
		if (trees)
		{
			ret.merkle_trees.reserve(trees.list_size());
			ret.verified_leaf_hashes.reserve(trees.list_size());
			ret.merkle_tree_mask.reserve(trees.list_size());
			for (bdecode_node const de : trees.list_items())
			{
				if (de.type() != bdecode_node::dict_t)
					break;
				auto dh = de.dict_find_string("hashes");
				if (!dh || dh.string_length() % 32 != 0) break;

				ret.merkle_trees.emplace_back();
				ret.merkle_trees.back().reserve(dh.string_value().size() / 32);
				for (auto hashes = dh.string_value();
					!hashes.empty(); hashes = hashes.substr(32))
				{
					ret.merkle_trees.back().emplace_back(hashes);
				}

				if (bdecode_node const verified = de.dict_find_string("verified"))
				{
					string_view const str = verified.string_value();
					if (file_version == 1)
					{
						ret.verified_leaf_hashes.emplace_back(int(str.size()));
						for (std::size_t j = 0; j < str.size(); ++j)
						{
							if (str[j] == '1')
								ret.verified_leaf_hashes.back().set_bit(int(j));
						}
					}
					else
					{
						// mask has a bit per tree node and verified a bit per
						// block, neither is bounded by the piece count.
						ret.verified_leaf_hashes.push_back(
							bitfield_from_resume(str, std::numeric_limits<int>::max(), ec));
						if (ec)
							return ret;
					}
				}
				else
				{
					ret.verified_leaf_hashes.emplace_back();
				}

				if (bdecode_node const mask = de.dict_find_string("mask"))
				{
					string_view const str = mask.string_value();
					if (file_version == 1)
					{
						ret.merkle_tree_mask.emplace_back(int(str.size()));
						for (std::size_t j = 0; j < str.size(); ++j)
						{
							if (str[j] == '1')
								ret.merkle_tree_mask.back().set_bit(int(j));
						}
					}
					else
					{
						ret.merkle_tree_mask.push_back(
							bitfield_from_resume(str, std::numeric_limits<int>::max(), ec));
						if (ec)
							return ret;
					}
				}
				else
				{
					ret.merkle_tree_mask.emplace_back();
				}
			}

			TORRENT_ASSERT(ret.merkle_trees.size() == ret.merkle_tree_mask.size());
			TORRENT_ASSERT(ret.merkle_tree_mask.size() == ret.verified_leaf_hashes.size());
		}

		ret.total_uploaded = rd.dict_find_int_value("total_uploaded");
		ret.total_downloaded = rd.dict_find_int_value("total_downloaded");

		ret.active_time = int(rd.dict_find_int_value("active_time"));
		ret.finished_time = int(rd.dict_find_int_value("finished_time"));
		ret.seeding_time = int(rd.dict_find_int_value("seeding_time"));

		ret.last_seen_complete = std::time_t(rd.dict_find_int_value("last_seen_complete"));

		ret.last_download = std::time_t(rd.dict_find_int_value("last_download", 0));
		ret.last_upload = std::time_t(rd.dict_find_int_value("last_upload", 0));

		// scrape data cache. Older versions wrote the internal 24-bit "unknown"
		// sentinel (0xffffff) verbatim instead of -1
		auto const read_scrape = [&rd](char const* key) {
			std::int64_t const v = rd.dict_find_int_value(key, -1);
			return (v < 0 || v >= 0xffffff) ? -1 : int(v);
		};
		ret.num_complete = read_scrape("num_complete");
		ret.num_incomplete = read_scrape("num_incomplete");
		ret.num_downloaded = read_scrape("num_downloaded");

		// torrent settings
		ret.max_uploads = int(rd.dict_find_int_value("max_uploads", -1));
		ret.max_connections = int(rd.dict_find_int_value("max_connections", -1));
		ret.upload_limit = int(rd.dict_find_int_value("upload_rate_limit", -1));
		ret.download_limit = int(rd.dict_find_int_value("download_rate_limit", -1));

		// torrent flags
		apply_flag(ret.flags, rd, "seed_mode", torrent_flags::seed_mode);
		apply_flag(ret.flags, rd, "upload_mode", torrent_flags::upload_mode);
#ifndef TORRENT_DISABLE_SHARE_MODE
		apply_flag(ret.flags, rd, "share_mode", torrent_flags::share_mode);
#endif
		apply_flag(ret.flags, rd, "apply_ip_filter", torrent_flags::apply_ip_filter);
		apply_flag(ret.flags, rd, "paused", torrent_flags::paused);
		apply_flag(ret.flags, rd, "auto_managed", torrent_flags::auto_managed);
#ifndef TORRENT_DISABLE_SUPERSEEDING
		apply_flag(ret.flags, rd, "super_seeding", torrent_flags::super_seeding);
#endif
#if TORRENT_USE_I2P
		apply_flag(ret.flags, rd, "i2p", torrent_flags::i2p_torrent);
#endif
		apply_flag(ret.flags, rd, "sequential_download", torrent_flags::sequential_download);
		apply_flag(ret.flags, rd, "stop_when_ready", torrent_flags::stop_when_ready);
		apply_flag(ret.flags, rd, "disable_dht", torrent_flags::disable_dht);
		apply_flag(ret.flags, rd, "disable_lsd", torrent_flags::disable_lsd);
		apply_flag(ret.flags, rd, "disable_pex", torrent_flags::disable_pex);
		apply_flag(ret.flags, rd, "disable_v1_hashes", torrent_flags::disable_v1_hashes);
		apply_flag(ret.flags, rd, "allow_i2p_peers", torrent_flags::allow_i2p_peers);
		apply_flag(ret.flags, rd, "allow_clearnet_peers", torrent_flags::allow_clearnet_peers);

		ret.save_path = rd.dict_find_string_value("save_path");
		ret.part_file_dir = rd.dict_find_string_value("part_file_dir");
		ret.root_certificate = rd.dict_find_string_value("root_certificate");

#if TORRENT_ABI_VERSION == 1
		// deprecated in 1.2
		ret.url = rd.dict_find_string_value("url");
#endif

		bdecode_node const mapped_files = rd.dict_find_list("mapped_files");
		if (mapped_files)
		{
			file_index_t idx{};
			for (bdecode_node const item : mapped_files.list_items())
			{
				string_view const new_filename =
					item.type() == bdecode_node::string_t ? item.string_value() : string_view();
				if (!new_filename.empty())
					ret.renamed_files[idx] = new_filename;
				++idx;
			}
		}

		bdecode_node const mapped_path_elements = rd.dict_find_dict("mapped_path_elements");
		if (mapped_path_elements)
		{
			for (auto const [key, value] : mapped_path_elements.dict_items())
			{
				auto const idx = aux::parse_decimal(key);
				if (!idx || *idx < 0 || value.type() != bdecode_node::string_t
					|| value.string_length() == 0)
					continue;
				ret.renamed_path_elements[path_index_t(static_cast<std::uint32_t>(*idx))] =
					value.string_value();
			}
		}

#if TORRENT_ABI_VERSION < 4
		// for backwards compatibility, make sure the file_storage returned by
		// the deprecated files() has the final filenames as well
		if (ret.ti)
		{
			// resume data is untrusted, hold it to the same rules as
			// renamed_files::import_path_elements()
			using namespace std::literals::string_view_literals;
			path_index_t const end_path = ret.ti->layout().end_path_element();
			std::map<path_index_t, std::string> path_renames;
			for (auto const& [idx, name] : ret.renamed_path_elements)
			{
				if (idx >= end_path || name.empty()
					|| name.find_first_of("/\\\0"sv) != std::string::npos)
					continue;
				path_renames.emplace(idx, name);
			}
			ret.ti->internal_rename_path_elements(path_renames);
			file_index_t const end_file = ret.ti->layout().end_file();
			for (auto const& entry : ret.renamed_files)
			{
				if (entry.first >= end_file)
					continue;
				ret.ti->rename_file(entry.first, entry.second);
			}
		}
#endif

		ret.added_time = std::time_t(rd.dict_find_int_value("added_time", 0));
		ret.completed_time = std::time_t(rd.dict_find_int_value("completed_time", 0));

		// load file priorities except if the add_torrent_param file was set to
		// override resume data
		bdecode_node const file_priority = rd.dict_find_list("file_priority");
		if (file_priority)
		{
			ret.file_priorities.resize(
				aux::numeric_cast<std::size_t>(file_priority.list_size()), default_priority);
			std::size_t idx = 0;
			for (bdecode_node const item : file_priority.list_items())
			{
				std::int64_t const val = item.type() == bdecode_node::int_t
					? item.int_value()
					: std::int64_t(static_cast<std::uint8_t>(default_priority));
				ret.file_priorities[idx] =
					std::clamp(download_priority_t(static_cast<std::uint8_t>(val)),
						dont_download,
						top_priority);
				// this is suspicious, leave seed mode
				if (ret.file_priorities[idx] == dont_download)
				{
					ret.flags &= ~torrent_flags::seed_mode;
				}
				++idx;
			}
		}

		bdecode_node const trackers = rd.dict_find_list("trackers");
		if (trackers)
		{
			// it's possible to delete the trackers from a torrent and then save
			// resume data with an empty trackers list. Since we found a trackers
			// list here, these should replace whatever we find in the .torrent
			// file.
			ret.flags |= torrent_flags::deprecated_override_trackers;

			int tier = 0;
			for (bdecode_node const tier_list : trackers.list_items())
			{
				if (!tier_list || tier_list.type() != bdecode_node::list_t)
					continue;

				for (bdecode_node const url_node : tier_list.list_items())
				{
					string_view const url = url_node.type() == bdecode_node::string_t
						? url_node.string_value()
						: string_view();
					// resume data is parsed input, like a .torrent file or a
					// magnet link, so hold its tracker URLs to the same standard
					if (!aux::is_valid_tracker_url(url))
						continue;
					ret.trackers.emplace_back(url);
					ret.tracker_tiers.push_back(tier);
#if TORRENT_USE_I2P
					if (aux::is_i2p_url(ret.trackers.back())) ret.flags |= torrent_flags::i2p_torrent;
#endif
				}
				++tier;
			}
		}

		// if merge resume http seeds is not set, we need to clear whatever web
		// seeds we loaded from the .torrent file, because we want whatever's in
		// the resume file to take precedence. If there aren't even any fields in
		// the resume data though, keep the ones from the torrent
		bdecode_node const url_list = rd.dict_find_list("url-list");
		if (url_list)
		{
			// since we found http seeds in the resume data, they should replace
			// whatever web seeds are specified in the .torrent, by default
			ret.flags |= torrent_flags::deprecated_override_web_seeds;
			for (bdecode_node const item : url_list.list_items())
			{
				string_view const url =
					item.type() == bdecode_node::string_t ? item.string_value() : string_view();
				if (url.empty()) continue;
				// url_seeds holds encoded URLs. this is the same treatment the
				// url-list of a .torrent file gets when it is loaded
				ret.url_seeds.push_back(maybe_url_encode(url));
			}
		}

		// some sanity checking. Maybe we shouldn't be in seed mode anymore
		if (bdecode_node const pieces = rd.dict_find_string("pieces"))
		{
			if (file_version == 1)
			{
				char const* pieces_str = pieces.string_ptr();
				int const pieces_len = pieces.string_length();
				ret.have_pieces.resize(pieces_len);
				ret.verified_pieces.resize(pieces_len);
				bool any_verified = false;
				for (piece_index_t i : ret.verified_pieces.range())
				{
					// being in seed mode and missing a piece is not compatible.
					// Leave seed mode if that happens
					if (pieces_str[static_cast<int>(i)] & 1) ret.have_pieces.set_bit(i);
					else ret.have_pieces.clear_bit(i);

					if (pieces_str[static_cast<int>(i)] & 2)
					{
						ret.verified_pieces.set_bit(i);
						any_verified = true;
					}
					else
					{
						ret.verified_pieces.clear_bit(i);
					}
				}
				if (!any_verified) ret.verified_pieces.clear();
			}
			else if (file_version == 2)
			{
				ret.have_pieces = bitfield_from_resume(pieces.string_value(), piece_limit, ec);
				if (ec)
					return ret;
			}
		}

		if (bdecode_node const verified = rd.dict_find_string("verified"))
		{
			ret.verified_pieces = bitfield_from_resume(verified.string_value(), piece_limit, ec);
			if (ec)
				return ret;
		}

		if (bdecode_node const piece_priority = rd.dict_find_string("piece_priority"))
		{
			char const* prio_str = piece_priority.string_ptr();
			ret.piece_priorities.resize(aux::numeric_cast<std::size_t>(piece_priority.string_length()));
			for (std::size_t i = 0; i < ret.piece_priorities.size(); ++i)
			{
				ret.piece_priorities[i] = download_priority_t(std::clamp(
					static_cast<std::uint8_t>(prio_str[i])
					, static_cast<std::uint8_t>(dont_download)
					, static_cast<std::uint8_t>(top_priority)));
			}
		}

		int const v6_size = 18;
		int const v4_size = 6;
		using namespace libtorrent::aux; // for read_*_endpoint()
		if (bdecode_node const peers_entry = rd.dict_find_string("peers"))
		{
			char const* ptr = peers_entry.string_ptr();
			for (int i = v4_size - 1; i < peers_entry.string_length(); i += v4_size)
				ret.peers.push_back(read_v4_endpoint<tcp::endpoint>(ptr));
		}

		if (bdecode_node const peers_entry = rd.dict_find_string("peers6"))
		{
			char const* ptr = peers_entry.string_ptr();
			for (int i = v6_size - 1; i < peers_entry.string_length(); i += v6_size)
				ret.peers.push_back(read_v6_endpoint<tcp::endpoint>(ptr));
		}

		if (bdecode_node const peers_entry = rd.dict_find_string("banned_peers"))
		{
			char const* ptr = peers_entry.string_ptr();
			for (int i = v4_size - 1; i < peers_entry.string_length(); i += v4_size)
				ret.banned_peers.push_back(read_v4_endpoint<tcp::endpoint>(ptr));
		}

		if (bdecode_node const peers_entry = rd.dict_find_string("banned_peers6"))
		{
			char const* ptr = peers_entry.string_ptr();
			for (int i = v6_size - 1; i < peers_entry.string_length(); i += v6_size)
				ret.banned_peers.push_back(read_v6_endpoint<tcp::endpoint>(ptr));
		}

		// parse unfinished pieces
		if (bdecode_node const unfinished_entry = rd.dict_find_list("unfinished"))
		{
			for (bdecode_node const e : unfinished_entry.list_items())
			{
				if (e.type() != bdecode_node::dict_t) continue;
				piece_index_t const piece = piece_index_t(int(e.dict_find_int_value("piece", -1)));
				if (piece < piece_index_t(0)) continue;

				bdecode_node const bitmask = e.dict_find_string("bitmask");
				if (!bitmask || bitmask.string_length() == 0) continue;
				// each bit is a block within this piece, not a piece, so it's
				// bounded only by what fits in the int bit-count.
				ret.unfinished_pieces[piece] = bitfield_from_resume(
					bitmask.string_value(), std::numeric_limits<int>::max(), ec);
				if (ec)
					return ret;
			}
		}

		// we're loading this torrent from resume data. There's no need to
		// re-save the resume data immediately.
		ret.flags &= ~torrent_flags::need_save_resume;

		return ret;
	}

	add_torrent_params read_resume_data(span<char const> buffer, error_code& ec
		, load_torrent_limits const& cfg)
	{
		int pos;
		bdecode_node rd = bdecode(buffer, ec, &pos, cfg.max_decode_depth
			, cfg.max_decode_tokens);
		if (ec) return {};

		return read_resume_data(rd, ec, cfg.max_pieces);
	}

	add_torrent_params read_resume_data(bdecode_node const& rd, int const piece_limit)
	{
		error_code ec;
		auto ret = read_resume_data(rd, ec, piece_limit);
		if (ec) throw system_error(ec);
		return ret;
	}

	add_torrent_params read_resume_data(span<char const> buffer
		, load_torrent_limits const& cfg)
	{
		int pos;
		error_code ec;
		bdecode_node rd = bdecode(buffer, ec, &pos, cfg.max_decode_depth
			, cfg.max_decode_tokens);
		if (ec) throw system_error(ec);

		auto ret = read_resume_data(rd, ec, cfg.max_pieces);
		if (ec) throw system_error(ec);
		return ret;
	}
}
