/*

Copyright (c) 2023, Vladimir Golovnev
Copyright (c) 2016-2022, Arvid Norberg
Copyright (c) 2017-2018, 2020, Alden Torres
Copyright (c) 2017-2018, Steven Siloti
Copyright (c) 2018, Pavel Pimenov
Copyright (c) 2019, Mike Tzou
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/storage_utils.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/piece_block.hpp" // for torrent_byte_offset
#include "libtorrent/aux_/alloca.hpp"
#include "libtorrent/aux_/ceil_div.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/session.hpp" // for session::delete_files
#include "libtorrent/aux_/stat_cache.hpp"
#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/torrent_status.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/string_view.hpp"
#include "libtorrent/hasher.hpp"

#if TORRENT_HAS_SYMLINK
#include <unistd.h> // for symlink()
#include <fcntl.h> // for openat()
#include <sys/stat.h> // for lstat()
#include "libtorrent/aux_/file_descriptor.hpp"
#endif

#ifdef TORRENT_WINDOWS
#include "libtorrent/aux_/win_file_handle.hpp"
#else
#include <cstdlib> // for realpath()
#endif

#include <set>
#include <algorithm>
#include <limits>
#include <memory>

namespace libtorrent { namespace aux {

// Inode numbers are not compared since overlayfs and some network
// filesystems reuse them across distinct directories
bool same_directory(std::string const& lhs, std::string const& rhs)
{
	if (path_equal(lhs, rhs))
		return true;
#ifdef TORRENT_WINDOWS
	// the normalized final path has the case stored on disk, so it's compared
	// exactly. A directory may be case sensitive
	auto const canonical = [](std::string const& p) {
		std::wstring ret;
		native_path_string const native = convert_to_native_path_string(p);
#ifdef TORRENT_WINRT
		CREATEFILE2_EXTENDED_PARAMETERS params{};
		params.dwSize = sizeof(params);
		params.dwFileFlags = FILE_FLAG_BACKUP_SEMANTICS;
		win_file_handle const h = ::CreateFile2(native.c_str(),
			FILE_READ_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			OPEN_EXISTING,
			&params);
#else
		win_file_handle const h = ::CreateFileW(native.c_str(),
			FILE_READ_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr,
			OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS,
			nullptr);
#endif
		if (h.handle() == INVALID_HANDLE_VALUE)
			return ret;
		DWORD const size =
			::GetFinalPathNameByHandleW(h.handle(), nullptr, 0, FILE_NAME_NORMALIZED);
		if (size == 0)
			return ret;
		ret.resize(size);
		DWORD const len =
			::GetFinalPathNameByHandleW(h.handle(), &ret[0], size, FILE_NAME_NORMALIZED);
		ret.resize(len < size ? len : 0);
		return ret;
	};
	std::wstring const l = canonical(lhs);
	if (l.empty())
		return false;
	return l == canonical(rhs);
#else
	auto const canonical = [](std::string const& p) {
		return std::unique_ptr<char, decltype(&std::free)>(
			::realpath(p.c_str(), nullptr), &std::free);
	};
	auto const l = canonical(lhs);
	if (!l)
		return false;
	auto const r = canonical(rhs);
	return r && string_view(l.get()) == string_view(r.get());
#endif
}

	std::pair<status_t, std::string> move_storage(filenames const& f
		, std::string save_path
		, std::string const& destination_save_path
		, std::function<void(std::string const&, error_code&)> const& move_partfile
		, move_flags_t const flags, storage_error& ec)
	{
		TORRENT_ASSERT(flags == move_flags_t::always_replace_files
			|| flags == move_flags_t::fail_if_exist || flags == move_flags_t::dont_replace
			|| flags == move_flags_t::reset_save_path
			|| flags == move_flags_t::reset_save_path_unchecked);

		status_t ret{};
		std::string const new_save_path = absolute(destination_save_path);

		// every file is already in place. Moving them onto themselves would make
		// fail_if_exist fail and dont_replace request a full check
		if (flags != move_flags_t::reset_save_path && same_directory(save_path, new_save_path))
			return {status_t{}, new_save_path};

		// check to see if any of the files exist
		if (flags == move_flags_t::fail_if_exist)
		{
			file_status s;
			error_code err;
			stat_file(new_save_path, &s, err);
			if (err != boost::system::errc::no_such_file_or_directory)
			{
				// the directory exists, check all the files
				for (auto const i : f.file_range())
				{
					// files moved out to absolute paths are ignored
					if (f.file_absolute_path(i)) continue;

					// a dangling symlink still counts as existing
					stat_file(f.file_path(i, new_save_path), &s, err, dont_follow_links);
					if (err != boost::system::errc::no_such_file_or_directory)
					{
						ec.ec = err;
						ec.file(i);
						ec.operation = operation_t::file_stat;
						return { disk_status::file_exist, save_path };
					}
				}
			}
		}

		{
			file_status s;
			error_code err;
			stat_file(new_save_path, &s, err);
			if (err == boost::system::errc::no_such_file_or_directory)
			{
				err.clear();
				create_directories(new_save_path, err);
				if (err)
				{
					ec.ec = err;
					ec.file(file_index_t(-1));
					ec.operation = operation_t::mkdir;
					return { disk_status::fatal_disk_error, save_path };
				}
			}
			else if (err)
			{
				ec.ec = err;
				ec.file(file_index_t(-1));
				ec.operation = operation_t::file_stat;
				return { disk_status::fatal_disk_error, save_path };
			}
		}

		if (flags == move_flags_t::reset_save_path)
			return { disk_status::need_full_check, new_save_path };

		if (flags == move_flags_t::reset_save_path_unchecked)
			return { status_t{}, new_save_path };

		// indices of all files we ended up copying. These need to be deleted
		// later
		aux::vector<bool, file_index_t> copied_files(std::size_t(f.num_files()), false);

		// indices of files left untouched: either the destination already had
		// them (dont_replace) or the source didn't have them to begin with. A
		// rollback must leave these alone too, since there's nothing to undo
		// for them
		aux::vector<bool, file_index_t> skipped_files(std::size_t(f.num_files()), false);

		// track how far we got in case of an error
		file_index_t file_index{};
		// reused by copy_file() across all files of this move, to avoid
		// re-allocating the copy buffer (and re-querying the filesystem
		// block size) for every file
		copy_file_buffer copy_buf;
		for (auto const i : f.file_range())
		{
			// files moved out to absolute paths are not moved
			if (f.file_absolute_path(i)) continue;

			std::string const old_path = combine_path(save_path, f.file_path(i));
			std::string const new_path = combine_path(new_save_path, f.file_path(i));

			error_code ignore;
			// a dangling symlink still counts as existing
			if (flags == move_flags_t::dont_replace && exists(new_path, ignore, dont_follow_links))
			{
				ret |= disk_status::need_full_check;
				skipped_files[i] = true;
				continue;
			}

#if TORRENT_HAS_SYMLINK
			// rename() keeps a link's relative target text, which resolves
			// differently if create_directories() followed a symlink in the
			// destination. create_symlink() validates the directory the link ends
			// up in. A link the torrent doesn't declare isn't ours to move
			bool const declared_symlink = bool(f.file_flags(i) & file_storage::flag_symlink);
			file_status old_stat;
			error_code stat_ec;
			stat_file(old_path, &old_stat, stat_ec, dont_follow_links);
			if (stat_ec == boost::system::errc::no_such_file_or_directory)
			{
				skipped_files[i] = true;
				continue;
			}
			bool const actual_symlink = bool(old_stat.mode & file_status::symlink);
			if (stat_ec)
			{
				ec.ec = stat_ec;
				ec.operation = operation_t::file_stat;
			}
			else if (declared_symlink != actual_symlink)
			{
				ec.ec = errors::mismatching_file_type;
				ec.operation = operation_t::file_stat;
			}
			else if (declared_symlink)
			{
				std::string const target =
					lexically_relative(parent_path(f.file_path(i)), f.symlink(i));
				create_symlink(target, new_path, ec);
				// only replace the existing entry once create_symlink() has
				// validated the directory it's in
				struct ::stat dst;
				if (flags == move_flags_t::always_replace_files
					&& ec.operation == operation_t::symlink
					&& ec.ec == boost::system::errc::file_exists
					&& ::lstat(new_path.c_str(), &dst) == 0
					&& (S_ISREG(dst.st_mode) || S_ISLNK(dst.st_mode)))
				{
					remove(new_path, ec.ec);
					if (ec.ec)
						ec.operation = operation_t::file_remove;
					else
						create_symlink(target, new_path, ec);
				}
				if (!ec)
				{
					copied_files[i] = true;
					continue;
				}
			}
			if (ec)
			{
				ec.file(i);
				file_index = i;
				break;
			}
#endif

			// TODO: ideally, if we end up copying files because of a move across
			// volumes, the source should not be deleted until they've all been
			// copied. That would let us rollback with higher confidence.
			move_file(old_path, new_path, ec);

			// if the source file doesn't exist. That's not a problem
			// we just ignore that file
			if (ec.ec == boost::system::errc::no_such_file_or_directory)
			{
				ec.ec.clear();
				skipped_files[i] = true;
			}
			else if (ec
				&& ec.ec != boost::system::errc::invalid_argument
				&& ec.ec != boost::system::errc::permission_denied)
			{
				// moving the file failed
				// on OSX, the error when trying to rename a file across different
				// volumes is EXDEV, which will make it fall back to copying.
				ec.ec.clear();
				copy_file(old_path, new_path, ec, copy_buf);
				if (!ec) copied_files[i] = true;
			}

			if (ec)
			{
				ec.file(i);
				file_index = i;
				break;
			}
		}

		if (!ec && move_partfile)
		{
			error_code e;
			move_partfile(new_save_path, e);
			if (e)
			{
				ec.ec = e;
				ec.file(torrent_status::error_file_partfile);
				ec.operation = operation_t::partfile_move;
				file_index = f.end_file();
			}
		}

		if (ec)
		{
			// rollback
			while (--file_index >= file_index_t(0))
			{
				// files moved out to absolute paths are not moved
				if (f.file_absolute_path(file_index)) continue;

				// if we ended up copying the file, don't do anything during
				// roll-back
				if (copied_files[file_index]) continue;

				// nothing was moved for this file to begin with
				if (skipped_files[file_index])
					continue;

				std::string const old_path = combine_path(save_path, f.file_path(file_index));
				std::string const new_path = combine_path(new_save_path, f.file_path(file_index));

				// ignore errors when rolling back
				storage_error ignore;
				move_file(new_path, old_path, ignore);
			}

			return { disk_status::fatal_disk_error, save_path };
		}

		// TODO: 2 technically, this is where the transaction of moving the files
		// is completed. This is where the new save_path should be committed. If
		// there is an error in the code below, that should not prevent the new
		// save path to be set. Maybe it would make sense to make the save_path
		// an in-out parameter

		std::set<std::string> subdirs;
		for (auto const i : f.file_range())
		{
			// files moved out to absolute paths are not moved
			if (f.file_absolute_path(i)) continue;

			if (has_parent_path(f.file_path(i)))
				subdirs.insert(parent_path(f.file_path(i)));

			// if we ended up renaming the file instead of moving it, there's no
			// need to delete the source.
			if (copied_files[i] == false) continue;

			std::string const old_path = combine_path(save_path, f.file_path(i));

			// we may still have some files in old save_path
			// eg. if (flags == dont_replace && exists(new_path))
			// ignore errors when removing
			error_code ignore;
			remove(old_path, ignore);
		}

		for (std::string const& s : subdirs)
		{
			error_code err;
			std::string subdir = combine_path(save_path, s);

			while (!path_equal(subdir, save_path) && !err)
			{
				remove(subdir, err);
				subdir = parent_path(subdir);
			}
		}

		return { ret, new_save_path };
	}

	namespace {

	void delete_one_file(std::string const& p, error_code& ec)
	{
		remove(p, ec);

		if (ec == boost::system::errc::no_such_file_or_directory)
			ec.clear();
	}

	}

	void delete_files(filenames const& fs, std::string const& save_path
		, std::string const& part_file, remove_flags_t const options, storage_error& ec)
	{
		if (options & session::delete_files)
		{
			// delete the files from disk
			std::set<std::string> directories;
			using iter_t = std::set<std::string>::iterator;
			for (auto const i : fs.file_range())
			{
				std::string const fp = fs.file_path(i);
				bool const complete = fs.file_absolute_path(i);
				std::string const p = complete ? fp : combine_path(save_path, fp);
				if (!complete)
				{
					std::string bp = parent_path(fp);
					std::pair<iter_t, bool> ret;
					ret.second = true;
					while (ret.second && !bp.empty())
					{
						ret = directories.insert(combine_path(save_path, bp));
						bp = parent_path(bp);
					}
				}
				delete_one_file(p, ec.ec);
				if (ec) { ec.file(i); ec.operation = operation_t::file_remove; }
			}

			// remove the directories. Reverse order to delete
			// subdirectories first

			for (auto i = directories.rbegin()
				, end(directories.rend()); i != end; ++i)
			{
				error_code error;
				delete_one_file(*i, error);
				if (error && !ec)
				{
					ec.file(file_index_t(-1));
					ec.ec = error;
					ec.operation = operation_t::file_remove;
				}
			}
		}

		// when we're deleting "files", we also delete the part file
		if ((options & session::delete_partfile)
			|| (options & session::delete_files))
		{
			error_code error;
			remove(part_file, error);
			if (error && error != boost::system::errc::no_such_file_or_directory)
			{
				ec.file(file_index_t(-1));
				ec.ec = error;
				ec.operation = operation_t::file_remove;
			}
		}
	}

	void rename_file(filenames const& names,
		renamed_files& renamed,
		file_index_t const index,
		std::string const& new_filename,
		std::string const& save_path,
		storage_error& ec)
	{
		file_storage const& fs = names.files();
		TORRENT_ASSERT(index >= file_index_t(0));
		TORRENT_ASSERT(index < fs.end_file());
		if (index < file_index_t(0) || index >= fs.end_file())
			return;
		std::string const old_name = names.file_path(index, save_path);

		// this also tells us whether old_name is itself a symlink, which
		// must match what the torrent declares
		file_status old_stat;
		stat_file(old_name, &old_stat, ec.ec, dont_follow_links);
		if (ec.ec == boost::system::errc::no_such_file_or_directory
			|| ec.ec == boost::system::errc::filename_too_long)
		{
			// if the old file doesn't exist, just succeed and change the
			// filename that will be created. This shortcut is important
			// because the destination directory may not exist yet, which
			// would cause a failure even though we're not moving a file
			// (yet). It's better for it to fail later when we try to write
			// to the file the first time, because the user then will have
			// had a chance to make the destination directory valid.
			ec.ec.clear();
			renamed.rename_file(fs, index, new_filename);
			return;
		}
		if (ec.ec)
		{
			ec.file(index);
			ec.operation = operation_t::file_stat;
			return;
		}

#if TORRENT_HAS_SYMLINK
		bool const old_is_symlink = bool(old_stat.mode & file_status::symlink);
		bool const declared_symlink = bool(fs.file_flags(index) & file_storage::flag_symlink);
		if (old_is_symlink != declared_symlink)
		{
			// what's on disk does not match what the torrent expects;
			// it's not safe to assume ownership of this file
			ec.ec = errors::mismatching_file_type;
			ec.file(index);
			ec.operation = operation_t::file_stat;
			return;
		}
#endif

		std::string const new_path =
			is_absolute(new_filename) ? new_filename : combine_path(save_path, new_filename);
		std::string const new_dir = parent_path(new_path);

		error_code best_effort;
		if (exists(new_path, best_effort, dont_follow_links))
		{
			// We don't want to overwrite an existing file
			ec.ec = error_code(boost::system::errc::file_exists, generic_category());
			ec.file(index);
			ec.operation = operation_t::file_rename;
			return;
		}

#if TORRENT_HAS_SYMLINK
		if (old_is_symlink)
		{
			// a renamed link keeps its relative target text, which resolves
			// differently at another depth. new_filename may be absolute, so the
			// target is anchored to save_path
			std::string const target =
				lexically_relative(new_dir, combine_path(save_path, names.symlink(index)));
			create_symlink(target, new_path, ec);
			if (ec)
			{
				ec.file(index);
				return;
			}
			error_code ignore;
			remove(old_name, ignore);
			renamed.rename_file(fs, index, new_filename);
			return;
		}
#endif

		create_directories(new_dir, ec.ec);
		if (ec.ec)
		{
			ec.file(index);
			ec.operation = operation_t::mkdir;
			return;
		}

		rename(old_name, new_path, ec.ec);

		// if old_name doesn't exist, that's not an error
		// here. Once we start writing to the file, it will
		// be written to the new filename
		if (ec.ec == boost::system::errc::no_such_file_or_directory)
		{
			ec.ec.clear();
		}
		else if (ec.ec == boost::system::errc::invalid_argument
			|| ec.ec == boost::system::errc::permission_denied)
		{
			ec.operation = operation_t::file_rename;
		}
		else if (ec)
		{
			// the rename failed, for a reason other than the two above,
			// which are unlikely to be fixed by copying instead (e.g.
			// EXDEV, when old_name and new_path are on different volumes)
			ec.ec.clear();
			copy_file_buffer buf;
			copy_file(old_name, new_path, ec, buf);
			if (!ec)
			{
				error_code ignore;
				remove(old_name, ignore);
			}
		}

		if (ec)
		{
			ec.file(index);
			return;
		}

		renamed.rename_file(fs, index, new_filename);
	}

namespace {

std::int64_t get_filesize(stat_cache& stat, file_index_t const file_index
	, filenames const& fs, std::string const& save_path, storage_error& ec)
{
	error_code error;
	std::int64_t const size = stat.get_filesize(file_index, fs, save_path, error);

	if (size >= 0) return size;
	if (error != boost::system::errc::no_such_file_or_directory)
	{
		ec.ec = error;
		ec.file(file_index);
		ec.operation = operation_t::file_stat;
	}
	else
	{
		ec.ec = errors::mismatching_file_size;
		ec.file(file_index);
		ec.operation = operation_t::file_stat;
	}
	return -1;
}

void clear_missing_pieces(filenames const& fs,
	file_index_t const file_index,
	stat_cache& stat,
	std::string const& save_path,
	typed_bitfield<piece_index_t>& pieces)
{
	error_code err;
	std::int64_t on_disk_size = stat.get_filesize(file_index, fs, save_path, err);
	if (on_disk_size < 0)
	{
		// a transient stat error (permissions, I/O, ...) is not proof of
		// absence; only a confirmed "doesn't exist" is certain enough to
		// act on. this also covers is_a_directory, whose size bears no
		// relation to the torrent's file content
		if (err != boost::system::errc::no_such_file_or_directory)
			return;
		on_disk_size = 0;
	}

	std::int64_t const expected = fs.file_size(file_index);
	if (on_disk_size >= expected)
		return;

	piece_index_t const first_missing = fs.map_file(file_index, on_disk_size, 0).piece;
	piece_index_t const end_clear = aux::file_piece_range_inclusive(fs, file_index)._end;

	for (piece_index_t p = first_missing; p < end_clear; ++p)
		pieces.clear_bit(p);
}

}

std::optional<file_slice> get_read_ahead_range(file_storage const& fs,
	aux::vector<download_priority_t, file_index_t> const& file_priority,
	std::function<bool(file_index_t)> const& use_partfile,
	piece_index_t const piece,
	read_ahead_hint const read_ahead)
{
	TORRENT_ASSERT(read_ahead.num_blocks > 0);
	std::int64_t const torrent_offset =
		torrent_byte_offset(piece, read_ahead.first_block * default_block_size, fs.piece_length());
	if (torrent_offset >= fs.total_size())
		return std::nullopt;
	file_index_t const file_index = fs.file_index_at_offset(torrent_offset);

	// pad files have no real content to advise on, and files served from
	// the part file (skipped, zero-priority files) have no corresponding
	// on-disk data at this location either
	if (fs.pad_file_at(file_index))
		return std::nullopt;
	if (file_index < file_priority.end_index() && file_priority[file_index] == dont_download
		&& use_partfile(file_index))
		return std::nullopt;

	std::int64_t const file_offset = torrent_offset - fs.file_offset(file_index);
	std::int64_t const file_bytes_left = fs.file_size(file_index) - file_offset;
	std::int64_t const len = std::min<std::int64_t>(
		std::int64_t(read_ahead.num_blocks) * default_block_size, file_bytes_left);
	return file_slice{file_index, file_offset, len};
}

typed_bitfield<piece_index_t> check_pieces(filenames const& fs,
	aux::vector<download_priority_t, file_index_t> const& file_priority,
	stat_cache& stat,
	std::string const& save_path,
	std::function<bool(file_index_t)> const& use_partfile,
	std::function<bool(piece_index_t)> const& partfile_has_piece)
{
	typed_bitfield<piece_index_t> pieces;
	pieces.resize(fs.num_pieces(), true);

	for (file_index_t const i : fs.file_range())
	{
		if (fs.pad_file_at(i) || fs.file_size(i) == 0)
			continue;

		// a zero-priority file is only redirected to the part file if the
		// storage says so; otherwise its data is at its expected path
		bool const skipped = i < file_priority.end_index() && file_priority[i] == dont_download;
		if (!skipped || !use_partfile(i))
		{
			clear_missing_pieces(fs, i, stat, save_path, pieces);
			continue;
		}

		if (!partfile_has_piece)
			continue;
		for (piece_index_t const p : aux::file_piece_range_exclusive(fs, i))
			if (!partfile_has_piece(p))
				pieces.clear_bit(p);
	}
	return pieces;
}

	bool verify_resume_data(add_torrent_params const& rd
		, aux::vector<std::string, file_index_t> const& links
		, filenames const& fs
		, aux::vector<download_priority_t, file_index_t> const& file_priority
		, stat_cache& stat
		, std::string const& save_path
		, storage_error& ec)
	{
#ifdef TORRENT_DISABLE_MUTABLE_TORRENTS
		TORRENT_UNUSED(links);
#else
		bool added_files = false;
		if (!links.empty())
		{
			TORRENT_ASSERT(int(links.size()) == fs.num_files());
			// if this is a mutable torrent, and we need to pick up some files
			// from other torrents, do that now. Note that there is an inherent
			// race condition here. We checked if the files existed on a different
			// thread a while ago. These files may no longer exist or may have been
			// moved. If so, we just fail. The user is responsible to not touch
			// other torrents until a new mutable torrent has been completely
			// added.
			for (auto const idx : fs.file_range())
			{
				std::string const& s = links[idx];
				if (s.empty()) continue;

				error_code err;
				std::string file_path = fs.file_path(idx, save_path);
				create_hard_link(s, file_path, err);
				if (err == boost::system::errc::no_such_file_or_directory)
				{
					// we create directories lazily, so it's possible it hasn't
					// been created yet. Create the directories now and try
					// again
					create_directories(parent_path(file_path), err);

					if (err)
					{
						ec.file(idx);
						ec.operation = operation_t::mkdir;
						return false;
					}

					create_hard_link(s, file_path, err);
				}

				// if the file already exists, that's not an error
				if (err == boost::system::errc::file_exists)
					continue;

				// TODO: 2 is this risky? The upper layer will assume we have the
				// whole file. Perhaps we should verify that at least the size
				// of the file is correct
				if (err)
				{
					ec.ec = err;
					ec.file(idx);
					ec.operation = operation_t::file_hard_link;
					return false;
				}
				added_files = true;
				stat.set_dirty(idx);
			}
		}
#endif // TORRENT_DISABLE_MUTABLE_TORRENTS

		bool const seed = (rd.have_pieces.size() >= fs.num_pieces()
			&& rd.have_pieces.all_set())
			|| (rd.flags & torrent_flags::seed_mode);

		if (seed)
		{
			for (file_index_t const file_index : fs.file_range())
			{
				if (fs.pad_file_at(file_index)) continue;

				// files with priority zero may not have been saved to disk at their
				// expected location, but is likely to be in a partfile. Just exempt it
				// from checking
				if (file_index < file_priority.end_index()
					&& file_priority[file_index] == dont_download
					&& !(rd.flags & torrent_flags::seed_mode))
					continue;

				std::int64_t const size = get_filesize(stat, file_index, fs
					, save_path, ec);
				if (size < 0) return false;

				if (size < fs.file_size(file_index))
				{
					ec.ec = errors::mismatching_file_size;
					ec.file(file_index);
					ec.operation = operation_t::check_resume;
					return false;
				}
			}
			return true;
		}

#ifndef TORRENT_DISABLE_MUTABLE_TORRENTS
		// always trigger a full recheck when we pull in files from other
		// torrents, via hard links
		// TODO: it would seem reasonable to, instead, set the have_pieces bits
		// for the pieces representing these files, and resume with the normal
		// logic
		if (added_files) return false;
#endif

		// parse have bitmask. Verify that files touched by completed pieces
		// actually exist. A completed piece may span multiple files.
		for (file_index_t const file_index : fs.file_range())
		{
			// files with priority zero may not have been saved to disk at their
			// expected location, but is likely to be in a partfile. Just exempt it
			// from checking
			if (file_index < file_priority.end_index()
				&& file_priority[file_index] == dont_download)
				continue;

			if (fs.pad_file_at(file_index)) continue;
			if (fs.file_size(file_index) == 0) continue;

			auto const piece_range = aux::file_piece_range_inclusive(fs, file_index);
			piece_index_t const start_piece = piece_range._begin;

			piece_index_t const end_piece = std::min(piece_range._end, rd.have_pieces.end_index());

			bool has_completed_resume_piece = false;
			for (piece_index_t piece = start_piece; piece < end_piece; ++piece)
			{
				if (!rd.have_pieces.get_bit(piece)) continue;
				has_completed_resume_piece = true;
				break;
			}

			if (!has_completed_resume_piece) continue;

			if (get_filesize(stat, file_index, fs, save_path, ec) < 0) return false;
		}
		return true;
	}

	bool has_any_file(filenames const& fs,
		std::string const& save_path,
		std::string const& part_file_path,
		stat_cache& cache,
		storage_error& ec)
	{
		storage_error first_error;
		for (auto const i : fs.file_range())
		{
			// pad files are never stored on disk
			if (fs.pad_file_at(i))
				continue;

			error_code err;
			std::int64_t const sz = cache.get_filesize(i, fs, save_path, err);

			if (sz > 0)
				return true;

			// some files not existing is expected and not an error. Failing to
			// stat a file doesn't say anything about the other files, so keep
			// looking. The caller takes "false" to mean there's nothing on
			// disk to check. A directory in a file's place is not evidence
			// either way; it only reaches here for a dont_download file, whose
			// data may live in a partfile instead
			if (sz < 0 && !first_error && err != boost::system::errc::no_such_file_or_directory
				&& err != boost::system::errc::is_a_directory)
			{
				first_error.ec = err;
				first_error.file(i);
				first_error.operation = operation_t::file_stat;
			}
		}

		// the part file holds pieces overlapping priority-0 files, so it may be
		// the only data on disk
		error_code part_error;
		file_status s;
		stat_file(part_file_path, &s, part_error);
		if (!part_error)
			return true;

		if (!first_error && part_error != boost::system::errc::no_such_file_or_directory)
		{
			first_error.ec = part_error;
			first_error.file(torrent_status::error_file_partfile);
			first_error.operation = operation_t::file_stat;
		}

		// the error is only reported if we didn't find any file
		if (first_error)
		{
			ec = first_error;
			cache.clear();
		}
		return false;
	}

	int read_zeroes(span<char> buf)
	{
		std::fill(buf.begin(), buf.end(), '\0');
		return int(buf.size());
	}

	int hash_zeroes(hasher& ph, std::int64_t const size)
	{
		std::array<char, 64> zeroes;
		zeroes.fill(0);
		for (auto left = std::ptrdiff_t(size); left > 0; left -= zeroes.size())
			ph.update({zeroes.data(), std::min(std::ptrdiff_t(zeroes.size()), left)});
		return int(size);
	}

	void initialize_storage(filenames const& fs,
		std::string const& save_path,
		stat_cache& sc,
		aux::vector<download_priority_t, file_index_t> const& file_priority,
		std::function<void(file_index_t, storage_error&)> create_empty,
		std::function<void(file_index_t, std::int64_t)> oversized_file,
		storage_error& ec)
	{
		// create zero-sized files
		for (auto const file_index : fs.file_range())
		{
			// ignore files that have priority 0
			if (file_priority.end_index() > file_index
				&& file_priority[file_index] == dont_download)
			{
				continue;
			}

			// ignore pad files
			if (fs.pad_file_at(file_index)) continue;

			// this is just to see if the file exists
			error_code err;
			auto const sz = sc.get_filesize(file_index, fs, save_path, err);

			if (err && err != boost::system::errc::no_such_file_or_directory)
			{
				ec.file(file_index);
				ec.operation = operation_t::file_stat;
				ec.ec = err;
				break;
			}

			auto const fs_file_size = fs.file_size(file_index);
			if (!err && sz > fs_file_size)
			{
				// this file is oversized, alert the client
				oversized_file(file_index, sz);
			}

			// if the file is empty and doesn't already exist, create it
			// deliberately don't truncate files that already exist
			// if a file is supposed to have size 0, but already exists, we will
			// never truncate it to 0.
			if (fs_file_size == 0)
			{
				create_empty(file_index, ec);
				if (ec)
					return;
			}
			ec.ec.clear();
		}
	}

	void create_empty_entry(filenames const& fs,
		file_index_t const file_index,
		std::string const& save_path,
		storage_error& ec)
	{
		TORRENT_ASSERT(fs.file_size(file_index) == 0);
		std::string const path = fs.file_path(file_index, save_path);
		if (fs.file_flags(file_index) & file_storage::flag_symlink)
		{
#if TORRENT_HAS_SYMLINK
			// we make the symlink target relative to the link itself
			std::string const target =
				lexically_relative(parent_path(fs.file_path(file_index)), fs.symlink(file_index));
			create_symlink(target, path, ec);
			// create_symlink() refuses links whose target would not
			// resolve to the intended file. Skip it, rather than failing
			if (ec.ec == boost::system::errc::too_many_symbolic_link_levels)
				ec = storage_error();
			if (ec)
				ec.file(file_index);
#endif
			return;
		}

		// whatever is at the path may be a symlink from a session with symlink
		// support, or an unrelated file. Never truncate it or anything it
		// points to
		create_directories(parent_path(path), ec.ec);
		if (ec)
		{
			ec.file(file_index);
			ec.operation = operation_t::mkdir;
			return;
		}
		file_flags_t const flags = fs.file_flags(file_index);
		open_mode_t mode{};
		if (flags & file_storage::flag_executable)
			mode |= open_mode::executable;
		if (flags & file_storage::flag_hidden)
			mode |= open_mode::hidden;
		create_empty_file(path, mode, ec.ec);
		if (ec)
		{
			ec.file(file_index);
			ec.operation = operation_t::file_open;
		}
	}

#if TORRENT_HAS_SYMLINK
	bool target_traverses_symlink(string_view const target, string_view const link)
	{
		string_view const link_dir = rsplit_path(link).first;
		string_view top = link_dir;
		auto t = lsplit_path(target);
		for (; t.first == ".."; t = lsplit_path(t.second))
		{
			if (top.empty())
				return true;
			top = rsplit_path(top).first;
		}
#if TORRENT_USE_ASSERTS
		// symlink paths are sanitized and never contain "..", the only ones
		// are the leading ones that make the target relative to the link
		for (; !t.first.empty(); t = lsplit_path(t.second))
			TORRENT_ASSERT(t.first != "..");
#endif
		if (top.size() == link_dir.size())
			return false;

		// opening each directory relative to its parent resolves one path
		// element per level, stat() on each level would resolve the whole path
		std::string const base = !top.empty() ? std::string(top)
			: link_dir.front() == '/'		  ? std::string("/")
											  : std::string(".");
		file_descriptor dir = ::open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (dir.fd() < 0)
			return true;

		string_view rest = link_dir.substr(top.size());
		while (!rest.empty())
		{
			string_view name;
			std::tie(name, rest) = lsplit_path(rest);
			if (name.empty())
				continue;
			dir = ::openat(dir.fd(),
				std::string(name).c_str(),
				O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (dir.fd() < 0)
				return true;
		}
		return false;
	}
#endif

	void create_symlink(std::string const& target, std::string const& link, storage_error& ec)
	{
#if TORRENT_HAS_SYMLINK
		create_directories(parent_path(link), ec.ec);
		if (ec)
		{
			ec.operation = operation_t::mkdir;
			return;
		}
		// this must run after creating the directories, to check the ones the
		// link will actually be created in
		if (target_traverses_symlink(target, link))
		{
			ec.ec = boost::system::errc::make_error_code(
				boost::system::errc::too_many_symbolic_link_levels);
			ec.operation = operation_t::symlink;
			return;
		}
		if (::symlink(target.c_str(), link.c_str()) != 0)
		{
			int const error = errno;
			if (error == EEXIST)
			{
				// if the file exist, it may be a symlink already. if so,
				// just verify the link target is what it's supposed to be
				// note that readlink() does not null terminate the buffer
				char buffer[512];
				auto const ret = ::readlink(link.c_str(), buffer, sizeof(buffer));
				if (ret <= 0 || target != string_view(buffer, std::size_t(ret)))
				{
					ec.ec = error_code(error, generic_category());
					ec.operation = operation_t::symlink;
					return;
				}
			}
			else
			{
				ec.ec = error_code(error, generic_category());
				ec.operation = operation_t::symlink;
				return;
			}
		}
#else
		TORRENT_UNUSED(target);
		TORRENT_UNUSED(link);
		TORRENT_UNUSED(ec);
#endif
	}

	void move_file(std::string const& inf, std::string const& newf, storage_error& se)
	{
		se.ec.clear();

		// lstat: rename() moves the entry itself, regardless of what it resolves to
		file_status s;
		stat_file(inf, &s, se.ec, dont_follow_links);
		if (se)
		{
			se.operation = operation_t::file_stat;
			return;
		}

		if (has_parent_path(newf))
		{
			create_directories(parent_path(newf), se.ec);
			if (se)
			{
				se.operation = operation_t::mkdir;
				return;
			}
		}

		rename(inf, newf, se.ec);
		if (se)
			se.operation = operation_t::file_rename;
	}

	read_ahead_hint batch_read_ahead(jobqueue_t const& batch)
	{
		TORRENT_ASSERT(!batch.empty());
		int hint_first = std::numeric_limits<int>::max();
		int hint_end = 0;
		int batch_end = 0;
		for (auto it = batch.iterate(); it.get(); it.next())
		{
			auto const& a = std::get<job::read>(it.get()->action);
			batch_end = a.offset + int(a.buffer_size);
			if (a.read_ahead.num_blocks <= 0)
				continue;
			hint_first = std::min(hint_first, a.read_ahead.first_block);
			hint_end = std::max(hint_end, a.read_ahead.first_block + a.read_ahead.num_blocks);
		}
		// the batch is contiguous and in ascending offset order, so the last
		// job ends it
		hint_first = std::max(hint_first, ceil_div(batch_end, default_block_size));
		if (hint_end <= hint_first)
			return {};
		return {hint_first, hint_end - hint_first};
	}
}}
