/*

Copyright (c) 2003-2011, 2013-2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <map>
#include <set>
#include <vector>
#include <utility>
#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/crc.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include "libtorrent/string_view.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/aux_/resolve_duplicate_filenames.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/aux_/path.hpp"

// file_storage::paths() is deprecated as public API but is still called
// internally while resolving duplicate filenames.
#include "libtorrent/aux_/disable_deprecation_warnings_push.hpp"

#if defined(TORRENT_WINDOWS) || defined(TORRENT_OS2)
#define TORRENT_SEPARATOR '\\'
#else
#define TORRENT_SEPARATOR '/'
#endif

namespace libtorrent::aux {

namespace {

	template <class CRC>
	void process_string_lowercase(CRC& crc, string_view str)
	{
		for (char const c : str)
			crc.process_byte(aux::to_lower(c) & 0xff);
	}

	struct name_entry
	{
		file_index_t idx;
		int length;
	};

	// the hash of every directory, at every depth
	std::vector<std::pair<std::uint32_t, name_entry>> directory_hashes(file_storage const& fs)
	{
		std::vector<std::pair<std::uint32_t, name_entry>> ret;
		boost::crc_optimal<32, 0x1EDC6F41, 0xFFFFFFFF, 0xFFFFFFFF, true, true> crc;
		if (!fs.name().empty())
		{
			process_string_lowercase(crc, fs.name());
		}
		file_index_t path_index{-1};
		for (auto const& path : fs.paths())
		{
			auto local_crc = crc;
			if (!path.empty())
				local_crc.process_byte(TORRENT_SEPARATOR);
			int count = 0;
			for (char const c : path)
			{
				if (c == TORRENT_SEPARATOR)
					ret.push_back({local_crc.checksum(), {path_index, count}});
				local_crc.process_byte(aux::to_lower(c) & 0xff);
				++count;
			}
			ret.push_back({local_crc.checksum(), {path_index, int(path.size())}});
			--path_index;
		}
		return ret;
	}

	std::map<file_index_t, std::string> resolve_duplicate_filenames_slow(file_storage const& fs,
		std::vector<std::pair<std::uint32_t, name_entry>> const& dirs,
		aux::vector<std::uint32_t, file_index_t> const& file_hashes,
		int const max_duplicate_filenames,
		error_code& ec)
	{
		// maps filename hash to file index
		// or, if the file_index is negative, maps into the paths vector.
		// It starts out with all directories, so no file may collide with one
		std::multimap<std::uint32_t, name_entry> files(dirs.begin(), dirs.end());

		std::map<file_index_t, std::string> ret;

		std::vector<std::string> const& paths = fs.paths();

		// keep track of the total number of name collisions. If there are too
		// many, it's probably a malicious torrent and we should just fail
		int num_collisions = 0;

		// bounds the total cost of scanning entries with the same hash for a
		// real match, whether or not one is found.
		std::int64_t const max_bucket_scan = std::int64_t(fs.num_files()) * 16;
		std::int64_t bucket_scan_cost = 0;

		for (auto const i : fs.file_range())
		{
			// as long as this file already exists
			// increase the counter
			std::uint32_t const hash = file_hashes[i];
			auto range = files.equal_range(hash);
			if (range.first == range.second)
			{
				files.insert({hash, {i, 0}});
				continue;
			}

			bucket_scan_cost += std::distance(range.first, range.second);
			if (bucket_scan_cost > max_bucket_scan)
			{
				ec = errors::too_many_duplicate_filenames;
				return {};
			}

			std::string const this_name = fs.file_path(i);
			auto const match = std::find_if(
				range.first, range.second, [&](std::pair<std::uint32_t, name_entry> const& o) {
					// fs.file_path(idx) only gives a file's original name.
					// a file already renamed must be matched against the
					// name recorded in ret, or a later file with that
					// literal name would go undetected and collide with it.
					// directories are never renamed, so the idx < 0 branch
					// needs no such check.
					if (o.second.idx < file_index_t{})
						return aux::string_equal_no_case(
							combine_path(fs.name(),
								string_view(paths[std::size_t(-static_cast<int>(o.second.idx) - 1)])
									.substr(0, std::size_t(o.second.length))),
							this_name);
					auto const renamed = ret.find(o.second.idx);
					return renamed != ret.end()
						? aux::string_equal_no_case(renamed->second, this_name)
						: aux::string_equal_no_case(fs.file_path(o.second.idx), this_name);
				});

			if (match == range.second)
			{
				files.insert({hash, {i, 0}});
				continue;
			}

			// pad files are allowed to collide with each-other, as long as they have
			// the same size.
			file_index_t const other_idx = match->second.idx;
			if (other_idx >= file_index_t{}
				&& (fs.file_flags(i) & file_storage::flag_pad_file)
				&& (fs.file_flags(other_idx) & file_storage::flag_pad_file)
				&& fs.file_size(i) == fs.file_size(other_idx))
				continue;

			std::string filename = this_name;
			std::string base = remove_extension(filename);
			std::string ext = extension(filename);
			int cnt = 0;
			for (;;)
			{
				++num_collisions;
				if (num_collisions > max_duplicate_filenames)
				{
					ec = errors::too_many_duplicate_filenames;
					return {};
				}

				++cnt;
				char new_ext[50];
				std::snprintf(new_ext, sizeof(new_ext), ".%d%s", cnt, ext.c_str());
				filename = base + new_ext;

				boost::crc_optimal<32, 0x1EDC6F41, 0xFFFFFFFF, 0xFFFFFFFF, true, true> crc;
				process_string_lowercase(crc, filename);
				std::uint32_t const new_hash = crc.checksum();
				if (files.find(new_hash) == files.end())
				{
					files.insert({new_hash, {i, 0}});
					break;
				}
			}
			ret.insert({i, filename});
		}
		return ret;
	}

}

	std::map<file_index_t, std::string> resolve_duplicate_filenames(
		file_storage const& fs
		, int const max_duplicate_filenames
		, error_code& ec)
	{
		// TODO: this can be more efficient for v2 torrents
		auto const dirs = directory_hashes(fs);
		auto const file_hashes = fs.file_path_hashes();

		// insert all directories first, to make sure no files
		// are allowed to collied with them
		std::set<std::uint32_t> files;
		for (auto const& d : dirs)
			files.insert(d.first);
		for (std::uint32_t const h : file_hashes)
		{
			if (!files.insert(h).second)
			{
				// This filename appears to already exist!
				// If this happens, just start over and do it the slow way,
				// comparing full file names and come up with new names
				return resolve_duplicate_filenames_slow(
					fs, dirs, file_hashes, max_duplicate_filenames, ec);
			}
		}
		return {};
	}

}
