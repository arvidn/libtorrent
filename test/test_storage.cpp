/*

Copyright (c) 2005, 2007-2010, 2012-2022, Arvid Norberg
Copyright (c) 2016, 2018, 2021, Alden Torres
Copyright (c) 2016, Andrei Kurushin
Copyright (c) 2016-2018, Steven Siloti
Copyright (c) 2016, 2025, Vladimir Golovnev (glassez)
Copyright (c) 2018, d-komarov
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <filesystem>
#include <system_error>
#include "test.hpp"
#include "disk_io_test.hpp"
#include "setup_transfer.hpp"
#include "test_utils.hpp"
#include "settings.hpp"

#include "libtorrent/aux_/mmap_storage.hpp"
#include "libtorrent/aux_/posix_storage.hpp"
#include "libtorrent/aux_/pread_storage.hpp"
#include "libtorrent/aux_/file_view_pool.hpp"
#include "libtorrent/aux_/file_pool.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/read_resume_data.hpp"
#include "libtorrent/write_resume_data.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/storage_utils.hpp"
#include "libtorrent/aux_/session_settings.hpp"
#include "libtorrent/aux_/stat_cache.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "libtorrent/mmap_disk_io.hpp"
#include "libtorrent/posix_disk_io.hpp"
#include "libtorrent/pread_disk_io.hpp"
#include "libtorrent/flags.hpp"
#include "libtorrent/aux_/readwrite.hpp"
#include "libtorrent/load_torrent.hpp"

#include <algorithm> // for transform(), replace()
#include <array>
#include <cctype> // for toupper()
#include <atomic>
#include <memory>
#include <functional> // for bind
#include <fstream>
#include <iostream>
#include <thread>
#include <tuple> // for std::tie

#ifndef TORRENT_WINDOWS
#include <sys/stat.h>
#endif

using namespace std::placeholders;
using namespace lt;
namespace filesystem = std::filesystem;

namespace {

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
using lt::aux::mmap_storage;
#endif
using lt::aux::posix_storage;
using lt::aux::pread_storage;

constexpr int piece_size = 16 * 1024 * 16;
constexpr int half = piece_size / 2;

void delete_dirs(std::string path)
{
	path = absolute(path);
	std::error_code ec;
	filesystem::remove_all(path, ec);
	if (ec)
	{
		std::printf("remove_all \"%s\": %s\n", path.c_str(), ec.message().c_str());
	}
	TEST_CHECK(!exists(path));
}

void on_check_resume_data(lt::status_t const status,
	storage_error const& error,
	lt::typed_bitfield<lt::piece_index_t> const& checked_pieces,
	bool* done,
	bool* oversized,
	lt::typed_bitfield<lt::piece_index_t>* checked_pieces_out)
{
	if (checked_pieces_out)
		*checked_pieces_out = checked_pieces;
	std::cout << time_now_string() << " on_check_resume_data ret: "
		<< int(static_cast<std::uint8_t>(status));

	if (status & lt::disk_status::oversized_file)
	{
		std::cout << " oversized file(s) - ";
		*oversized = true;
	}
	else
	{
		*oversized = false;
	}

	if (status & lt::disk_status::fatal_disk_error)
	{
		std::cout << " disk error: " << error.ec.message()
			<< " file: " << error.file() << std::endl;
	}
	else if (status & lt::disk_status::need_full_check)
	{
		std::cout << " need full check" << std::endl;
	}
	else if (status & lt::disk_status::file_exist)
	{
		std::cout << " file exist" << std::endl;
	}
	else
	{
		std::cout << " success" << std::endl;
	}
	std::cout << std::endl;
	*done = true;
}

void on_piece_checked(piece_index_t, sha1_hash const&
	, storage_error const& error, bool* done)
{
	std::cout << time_now_string() << " on_piece_checked err: "
		<< error.ec.message() << '\n';
	*done = true;
}

void print_error(char const* call, int ret, storage_error const& ec)
{
	std::printf("%s: %s() returned: %d error: \"%s\" in file: %d operation: %s\n"
		, time_now_string().c_str(), call, ret, ec.ec.message().c_str()
		, static_cast<int>(ec.file()), operation_name(ec.operation));
}

void run_until(io_context& ios, bool const& done)
{
	while (!done)
	{
		ios.restart();
		ios.run_one_for(lt::milliseconds(100));
		std::cout << time_now_string() << " done: " << done << std::endl;
	}
}

lt::aux::torrent_info_ptr setup_torrent_info(std::vector<char>& buf)
{
	std::vector<lt::create_file_entry> fs;
	fs.emplace_back(combine_path("temp_storage", "test1.tmp"), 0x8000);
	fs.emplace_back(combine_path("temp_storage", combine_path("folder1", "test2.tmp")), 0x8000);
	fs.emplace_back(combine_path("temp_storage", combine_path("folder2", "test3.tmp")), 0);
	fs.emplace_back(combine_path("temp_storage", combine_path("_folder3", "test4.tmp")), 0);
	fs.emplace_back(combine_path("temp_storage", combine_path("_folder3", combine_path("subfolder", "test5.tmp"))), 0x8000);
	lt::create_torrent t(std::move(fs), 0x4000);

	sha1_hash h = hasher(std::vector<char>(0x4000, 0)).final();
	for (piece_index_t i(0); i < 6_piece; ++i) t.set_hash(i, h);

	buf = bencode(t.generate());
	return load_torrent_buffer(buf).ti;
}

// file_pool_type is a meta function returning the file pool type for a specific
// StorageType
// maybe this would be easier to follow if it was all bundled up in a
// traits class
template <typename StorageType>
struct file_pool_type {};

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
template <>
struct file_pool_type<mmap_storage>
{
	using type = aux::file_view_pool;
};
#endif

template <>
struct file_pool_type<posix_storage>
{
	using type = int;
};

template <>
struct file_pool_type<pread_storage>
{
	using type = aux::file_pool;
};

template <typename StorageType>
std::shared_ptr<StorageType> make_storage(storage_params const& p
	, typename file_pool_type<StorageType>::type& fp);

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
template <>
std::shared_ptr<mmap_storage> make_storage(storage_params const& p
	, aux::file_view_pool& fp)
{
	return std::make_shared<mmap_storage>(p, fp);
}
#endif

template <>
std::shared_ptr<posix_storage> make_storage(storage_params const& p
	, int&)
{
	return std::make_shared<posix_storage>(p);
}

template <>
std::shared_ptr<pread_storage> make_storage(storage_params const& p
	, aux::file_pool& fp)
{
	return std::make_shared<pread_storage>(p, fp);
}

template <typename StorageType, typename FilePool>
std::pair<std::shared_ptr<StorageType>, std::shared_ptr<torrent_info const>>
setup_torrent(
	FilePool& fp
	, std::vector<char>& buf
	, std::string const& test_path
	, aux::session_settings& set)
{
	auto info = setup_torrent_info(buf);

	aux::vector<download_priority_t, file_index_t> priorities;
	renamed_files rf;
	storage_params p{
		info->layout(),
		rf,
		test_path,
		{},
		storage_mode_allocate,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()
	};
	auto s = make_storage<StorageType>(p, fp);

	// allocate the files and create the directories
	storage_error se;
	s->initialize(set, se);
	if (se)
	{
		TEST_ERROR(se.ec.message().c_str());
		std::printf("mmap_storage::initialize %s: %d\n"
			, se.ec.message().c_str(), static_cast<int>(se.file()));
		throw system_error(se.ec);
	}

	return {s, info};
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
int write(std::shared_ptr<mmap_storage> s
	, aux::session_settings const& sett
	, span<char> buf
	, piece_index_t const piece, int const offset
	, aux::open_mode_t const mode
	, storage_error& error)
{
	return s->write(sett, buf, piece, offset, mode, disk_job_flags_t{}, error);
}

int read(std::shared_ptr<mmap_storage> s
	, aux::session_settings const& sett
	, span<char> buf
	, piece_index_t piece
	, int const offset
	, aux::open_mode_t mode
	, storage_error& ec)
{
	return s->read(sett, buf, piece, offset, mode, disk_job_flags_t{}, {}, ec);
}

void release_files(std::shared_ptr<mmap_storage> s, storage_error& ec)
{
	s->release_files(ec);
}
#endif

int write(std::shared_ptr<posix_storage> s
	, aux::session_settings const& sett
	, span<char> buf
	, piece_index_t const piece
	, int const offset
	, aux::open_mode_t
	, storage_error& error)
{
	return s->write(sett, buf, piece, offset, error);
}

int read(std::shared_ptr<posix_storage> s
	, aux::session_settings const& sett
	, span<char> buf
	, piece_index_t piece
	, int offset
	, aux::open_mode_t
	, storage_error& ec)
{
	return s->read(sett, buf, piece, offset, ec);
}

void release_files(std::shared_ptr<posix_storage>, storage_error&) {}

int write(std::shared_ptr<pread_storage> s
	, aux::session_settings const& sett
	, span<char> buf
	, piece_index_t const piece
	, int const offset
	, aux::open_mode_t mode
	, storage_error& error)
{
	return s->write(sett, buf, piece, offset, mode, disk_job_flags_t{}, error);
}

int read(std::shared_ptr<pread_storage> s
	, aux::session_settings const& sett
	, span<char> buf
	, piece_index_t piece
	, int offset
	, aux::open_mode_t mode
	, storage_error& ec)
{
	return s->read(sett, buf, piece, offset, mode, disk_job_flags_t{}, {}, ec);
}

void release_files(std::shared_ptr<pread_storage> s, storage_error& ec)
{
	s->release_files(ec);
}

std::vector<char> new_piece(std::size_t const size)
{
	std::vector<char> ret(size);
	aux::random_bytes(ret);
	return ret;
}

template <typename StorageType>
void run_storage_tests(std::shared_ptr<torrent_info const> info
	, lt::storage_mode_t storage_mode)
{
	lt::file_storage const& fs = info->layout();
	TORRENT_ASSERT(fs.num_files() > 0);
	{
	error_code ec;
	create_directory(absolute("temp_storage"), ec);
	if (ec)
		std::cout << "create_directory '" << absolute("temp_storage") << "': " << ec.message()
				  << std::endl;
	}
	int const num_pieces = fs.num_pieces();
	TEST_EQUAL(info->num_pieces(), num_pieces);

	std::vector<char> piece0 = new_piece(piece_size);
	std::vector<char> piece1 = new_piece(piece_size);
	std::vector<char> piece2 = new_piece(piece_size);

	aux::session_settings set;

	std::vector<char> piece(piece_size);

	{
	// avoid having two storages use the same files
	typename file_pool_type<StorageType>::type fp;
	boost::asio::io_context ios;
	aux::vector<download_priority_t, file_index_t> priorities;
	std::string const cwd = current_path();
	renamed_files rf;
	storage_params p{
		fs,
		rf,
		cwd,
		{},
		storage_mode,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2(),
	};
	auto s = make_storage<StorageType>(p, fp);

	storage_error ec;
	s->initialize(set, ec);
	TEST_CHECK(!ec);
	if (ec) print_error("initialize", 0, ec);

	int ret = 0;

	// write piece 1 (in slot 0)
	span<char> iov = span<char>(piece1).first(half);

	ret = write(s, set, iov, 0_piece, 0, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("write", ret, ec);

	iov = span<char>(piece1).last(half);
	ret = write(s, set, iov, 0_piece, half, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("write", ret, ec);

	// test unaligned read (where the bytes are aligned)
	iov = span<char>(piece).subspan(3, piece_size - 9);
	ret = read(s, set, iov, 0_piece, 3, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("read",ret, ec);
	TEST_CHECK(iov == span<char>(piece1).subspan(3, piece_size - 9));

	// test unaligned read (where the bytes are not aligned)
	iov = span<char>(piece).first(piece_size - 9);
	ret = read(s, set, iov, 0_piece, 3, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("read", ret, ec);
	TEST_CHECK(iov == span<char>(piece1).subspan(3, piece_size - 9));

	// verify piece 1
	iov = piece;
	ret = read(s, set, iov, 0_piece, 0, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("read", ret, ec);
	TEST_CHECK(piece == piece1);

	// do the same with piece 0 and 2 (in slot 1 and 2)
	iov = piece0;
	ret = write(s, set, iov, 1_piece, 0, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("write", ret, ec);

	iov = piece2;
	ret = write(s, set, iov, 2_piece, 0, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("write", ret, ec);

	// verify piece 0 and 2
	iov = piece;
	ret = read(s, set, iov, 1_piece, 0, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("read", ret, ec);
	TEST_CHECK(piece == piece0);

	iov = piece;
	ret = read(s, set, iov, 2_piece, 0, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(piece_size)) print_error("read", ret, ec);
	TEST_CHECK(piece == piece2);

	release_files(s, ec);
	}
}

template <typename StorageType>
void test_remove(std::string const& test_path)
{
	delete_dirs("temp_storage");

	std::vector<char> buf;
	typename file_pool_type<StorageType>::type fp;
	io_context ios;

	aux::session_settings set;
	auto [s, info] = setup_torrent<StorageType>(fp, buf, test_path, set);

	// directories are not created up-front, unless they contain
	// an empty file (all of which are created up-front, along with
	// all required directories)
	// files are created on first write
	TEST_CHECK(!exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("_folder3", combine_path("subfolder", "test5.tmp"))))));

	// this directory and file is created up-front because it's an empty file
	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder2", "test3.tmp")))));

	// this isn't
	TEST_CHECK(!exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder1", "test2.tmp")))));

	buf.resize(0x4000);
	span<char> b = {&buf[0], 0x4000};
	storage_error se;
	write(s, set, b, 2_piece, 0, aux::open_mode::write, se);

	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder1", "test2.tmp")))));
	TEST_CHECK(!exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("_folder3", combine_path("subfolder", "test5.tmp"))))));
	file_status st;
	error_code ec;
	stat_file(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder1", "test2.tmp"))), &st, ec);

	// if the storage truncates the file to the full size, it's 8, otherwise it's
	// 4
	TEST_CHECK(st.file_size == 0x8000 || st.file_size == 0x4000);

	write(s, set, b, 0_piece, 0, aux::open_mode::write, se);

	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("_folder3", combine_path("subfolder", "test5.tmp"))))));
	stat_file(combine_path(test_path, combine_path("temp_storage"
		, combine_path("_folder3", "test5.tmp"))), &st, ec);

	// if the storage truncates the file to the full size, it's 8, otherwise it's
	// 4
	TEST_CHECK(st.file_size == 0x8000 || st.file_size == 0x4000);

	s->delete_files(session::delete_files, se);
	if (se) print_error("delete_files", 0, se);

	if (se)
	{
		TEST_ERROR(se.ec.message().c_str());
		std::printf("mmap_storage::delete_files %s: %d\n"
			, se.ec.message().c_str(), static_cast<int>(se.file()));
	}

	TEST_CHECK(!exists(combine_path(test_path, "temp_storage")));
}

template <typename StorageType>
void test_rename(std::string const& test_path)
{
	delete_dirs("temp_storage");

	std::vector<char> buf;
	typename file_pool_type<StorageType>::type fp;
	io_context ios;
	aux::session_settings set;

	auto [s, info] = setup_torrent<StorageType>(fp, buf, test_path, set);
	file_storage const& fs = info->layout();

	// directories are not created up-front, unless they contain
	// an empty file
	std::string first_file = fs.file_path(0_file);
	for (auto const i : fs.file_range())
	{
		TEST_CHECK(!exists(combine_path(test_path, combine_path("temp_storage"
			, fs.file_path(i)))));
	}

	storage_error se;
	s->rename_file(0_file, "new_filename", se);
	if (se.ec)
	{
		std::printf("mmap_storage::rename_file failed: %s\n"
			, se.ec.message().c_str());
	}
	TEST_CHECK(!se.ec);

	// verify the rename affects actual disk I/O, not just accounting:
	// write piece 0 and confirm the data lands under the new name
	buf.resize(0x4000);
	span<char> const b = {&buf[0], 0x4000};
	write(s, set, b, 0_piece, 0, aux::open_mode::write, se);
	TEST_CHECK(!se.ec);
	// a bare filename with no directory component resolves relative to
	// the save path directly, not nested under the torrent's own name
	TEST_CHECK(exists(combine_path(test_path, "new_filename")));
	TEST_CHECK(!exists(combine_path(test_path, first_file)));
}

void test_rename_to_existing(
	std::string const& test_path, lt::disk_io_constructor_type const& disk_constructor)
{
	delete_dirs("temp_storage");

	std::vector<char> buf;
	auto info = setup_torrent_info(buf);
	file_storage const& fs = info->layout();
	boost::asio::io_context ios;
	aux::session_settings settings;
	counters cnt;
	auto disk_io = disk_constructor(ios, settings, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_io->abort(true); });
	aux::vector<download_priority_t, file_index_t> priorities;
	renamed_files renamed;
	storage_params params{fs,
		renamed,
		test_path,
		{},
		storage_mode_allocate,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()};
	auto const storage = disk_io->new_torrent(std::move(params), {});

	std::string const source_path = fs.file_path(0_file, test_path);
	std::string const new_filename = combine_path("temp_storage", "existing.tmp");
	std::string const destination_path = combine_path(test_path, new_filename);
	std::string const source_content = "source content";
	std::string const destination_content = "destination content";

	error_code ec;
	create_directories(parent_path(source_path), ec);
	TEST_CHECK(!ec);
	std::ofstream(source_path, std::ios::binary)
		.write(source_content.data(), static_cast<std::streamsize>(source_content.size()));
	std::ofstream(destination_path, std::ios::binary)
		.write(
			destination_content.data(), static_cast<std::streamsize>(destination_content.size()));

	storage_error se;
	bool done = false;
	std::string renamed_to;
	file_index_t renamed_index{-1};
	disk_io->async_rename_file(storage,
		0_file,
		new_filename,
		[&](std::string const& name, file_index_t const index, storage_error const& error) {
			renamed_to = name;
			renamed_index = index;
			se = error;
			done = true;
		});
	disk_io->submit_jobs();
	run_until(ios, done);

	TEST_CHECK(se.ec == boost::system::errc::file_exists);
	TEST_CHECK(se.operation == operation_t::file_rename);
	TEST_EQUAL(static_cast<int>(se.file()), 0);
	TEST_EQUAL(renamed_to, new_filename);
	TEST_EQUAL(renamed_index, 0_file);

	std::vector<char> content;
	TEST_EQUAL(load_file(source_path, content, ec), 0);
	TEST_CHECK(!ec);
	TEST_EQUAL(std::string(content.begin(), content.end()), source_content);

	TEST_EQUAL(load_file(destination_path, content, ec), 0);
	TEST_CHECK(!ec);
	TEST_EQUAL(std::string(content.begin(), content.end()), destination_content);
}

namespace {
std::int64_t file_size_on_disk(std::string const& path)
{
#ifdef TORRENT_WINDOWS
	native_path_string f = convert_to_native_path_string(path);
	// in order to open a directory, we need the FILE_FLAG_BACKUP_SEMANTICS
	HANDLE h = CreateFileW(f.c_str(), 0, FILE_SHARE_DELETE | FILE_SHARE_READ
		| FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	TEST_CHECK(h != INVALID_HANDLE_VALUE);
	FILE_STANDARD_INFO Standard;
	TEST_CHECK(GetFileInformationByHandleEx(h, FILE_INFO_BY_HANDLE_CLASS::FileStandardInfo, &Standard, sizeof(FILE_STANDARD_INFO)));
	CloseHandle(h);
	return Standard.AllocationSize.QuadPart;
#else
	struct ::stat st{};
	TEST_EQUAL(::stat(path.c_str(), &st), 0);
	return std::int64_t(st.st_blocks) * 512;
#endif
}
}

template <typename StorageType>
void test_pre_allocate()
{
	std::string const test_path = absolute("pre_allocate_test_path");
	delete_dirs(combine_path(test_path, "temp_storage"));

	filesystem_features const fs_features = query_filesystem_features();
	bool const supports_prealloc = fs_features.prealloc;
	// on some filesystems (nilfs2) preallocation isn't just a no-op, it
	// actively inflates on-disk usage beyond the logical file size. There's
	// nothing meaningful to assert about disk usage there.
	bool const prealloc_wastes_space = fs_features.prealloc_wastes_space;
	std::vector<char> buf;
	typename file_pool_type<StorageType>::type fp;
	io_context ios;

	aux::session_settings set;
	std::shared_ptr<torrent_info const> info = setup_torrent_info(buf);
	file_storage const& fs = info->layout();

	aux::vector<download_priority_t, file_index_t> priorities{
		lt::dont_download,
		lt::default_priority,
		lt::default_priority,
		lt::default_priority,
		lt::default_priority,
	};
	renamed_files rf;
	storage_params p{
		info->layout(),
		rf,
		test_path,
		{},
		storage_mode_allocate,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()
	};
	auto s = make_storage<StorageType>(p, fp);

	// allocate the files and create the directories
	storage_error se;
	s->initialize(set, se);
	if (se)
	{
		TEST_ERROR(se.ec.message().c_str());
		std::printf("storage::initialize %s: %d\n"
			, se.ec.message().c_str(), static_cast<int>(se.file()));
		throw system_error(se.ec);
	}

	std::vector<char> piece1 = new_piece(0x4000);
	span<char> iov = span<char>(piece1);

	// ensure all files, except the first one, have been allocated
	for (auto i : fs.file_range())
	{
		if (fs.file_size(i) > 0)
		{
			int ret = write(s, set, iov, fs.piece_index_at_file(i), 0, aux::open_mode::write, se);
			TEST_EQUAL(ret, int(iov.size()));
			TEST_CHECK(!se.ec);
		}

		error_code ec;
		file_status st;
		std::string const path = fs.file_path(i, test_path);
		stat_file(path, &st, ec);
		if (i == file_index_t{0})
		{
			// the first file has priority 0, and so should not be created
			TEST_EQUAL(ec, boost::system::errc::no_such_file_or_directory);
		}
		else
		{
			TEST_CHECK(!ec);
			if (ec)
				std::cerr << "error: " << ec.message() << std::endl;
			TEST_EQUAL(st.file_size, fs.file_size(i));

			if (supports_prealloc || fs.file_size(i) == 0)
			{
				TEST_CHECK(file_size_on_disk(path) >= fs.file_size(i));
			}
			else if (!prealloc_wastes_space)
			{
				TEST_CHECK(file_size_on_disk(path) <= fs.file_size(i));
			}
		}
	}

	std::cerr << "set file priority" << std::endl;
	// set priority of file 0 to non-zero, and make sure we create the file now
	priorities[0_file] = lt::default_priority;
	s->set_file_priority(set, priorities, se);
	TEST_CHECK(!se.ec);

	for (auto i : fs.file_range())
	{
		error_code ec;
		file_status st;
		std::string const path = fs.file_path(i, test_path);
		stat_file(path, &st, ec);
		if (ec)
			std::cerr << "error: " << ec.message() << std::endl;
		TEST_CHECK(!ec);

		if (supports_prealloc || fs.file_size(i) == 0)
		{
			TEST_CHECK(file_size_on_disk(path) >= fs.file_size(i));
		}
		else if (!prealloc_wastes_space)
		{
			TEST_CHECK(file_size_on_disk(path) <= fs.file_size(i));
		}
	}
}

using lt::operator""_bit;
using check_files_flag_t = lt::flags::bitfield_flag<std::uint64_t, struct check_files_flag_type_tag>;

constexpr check_files_flag_t sparse = 0_bit;
constexpr check_files_flag_t test_oversized = 1_bit;
constexpr check_files_flag_t zero_prio = 2_bit;

void test_check_files(check_files_flag_t const flags,
	lt::disk_io_constructor_type const disk_constructor,
	int const aio_threads = 1,
	int const hashing_threads = 0)
{
	std::string const test_path = current_path();

	error_code ec;
	constexpr int piece_size_check = 16 * 1024;
	delete_dirs("temp_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("temp_storage/test1.tmp", piece_size_check);
	fs.emplace_back("temp_storage/test2.tmp", piece_size_check * 2);
	fs.emplace_back("temp_storage/test3.tmp", piece_size_check);

	std::vector<char> piece0 = new_piece(piece_size_check);
	std::vector<char> piece2 = new_piece(piece_size_check);

	lt::create_torrent t(std::move(fs), piece_size_check);
	t.set_hash(0_piece, hasher(piece0).final());
	t.set_hash(1_piece, sha1_hash::max());
	t.set_hash(2_piece, sha1_hash::max());
	t.set_hash(3_piece, hasher(piece2).final());

	create_directory(combine_path(test_path, "temp_storage"), ec);
	if (ec) std::cout << "create_directory: " << ec.message() << std::endl;

	if (flags & test_oversized)
		piece2.push_back(0x42);

	ofstream(combine_path(test_path, combine_path("temp_storage", "test1.tmp")).c_str())
		.write(piece0.data(), std::streamsize(piece0.size()));
	ofstream(combine_path(test_path, combine_path("temp_storage", "test3.tmp")).c_str())
		.write(piece2.data(), std::streamsize(piece2.size()));

	std::shared_ptr<torrent_info const> info = load_torrent_buffer(bencode(t.generate())).ti;

	aux::session_settings set;
	boost::asio::io_context ios;
	counters cnt;

	aux::session_settings sett;
	sett.set_int(settings_pack::aio_threads, aio_threads);
	sett.set_int(settings_pack::hashing_threads, hashing_threads);
	std::unique_ptr<disk_interface> io = disk_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });

	aux::vector<download_priority_t, file_index_t> priorities;

	if (flags & zero_prio)
		priorities.resize(std::size_t(info->num_files()), download_priority_t{});

	renamed_files rf;
	storage_params p{
		info->layout(),
		rf,
		test_path,
		{},
		(flags & sparse) ? storage_mode_sparse : storage_mode_allocate,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()
	};

	auto st = io->new_torrent(std::move(p), std::shared_ptr<void>());

	bool done = false;
	bool oversized = false;
	add_torrent_params frd;
	aux::vector<std::string, file_index_t> links;
	lt::typed_bitfield<lt::piece_index_t> checked_pieces;
	io->async_check_files(st,
		&frd,
		links,
		std::bind(&on_check_resume_data, _1, _2, _3, &done, &oversized, &checked_pieces));
	io->submit_jobs();
	ios.restart();
	run_until(ios, done);

	TEST_EQUAL(oversized, bool(flags & test_oversized));

	// test1.tmp (piece 0) and test3.tmp (piece 3) are written to disk with
	// the correct (or, under test_oversized, larger) size; test2.tmp
	// (pieces 1 and 2) is never created at all. This should hold
	// regardless of zero_prio (which routes file presence through the
	// part-file path in check_pieces() instead of the plain size check).
	TEST_EQUAL(checked_pieces.size(), info->num_pieces());
	TEST_CHECK(checked_pieces.get_bit(0_piece));
	TEST_CHECK(!checked_pieces.get_bit(1_piece));
	TEST_CHECK(!checked_pieces.get_bit(2_piece));
	TEST_CHECK(checked_pieces.get_bit(3_piece));

	for (auto const i : info->piece_range())
	{
		done = false;
		io->async_hash(st, i, {}
			, disk_interface::sequential_access | disk_interface::volatile_read | disk_interface::v1_hash
			, std::bind(&on_piece_checked, _1, _2, _3, &done));
		io->submit_jobs();
		ios.restart();
		run_until(ios, done);
	}

	int outstanding = 3;
	int hashes_done = 0;
	bool release_done = false;
	sha1_hash const expected_hash = hasher(piece0).final();
	auto hash_handler =
		[&](piece_index_t const piece, sha1_hash const& hash, storage_error const& error) {
			TEST_EQUAL(piece, 0_piece);
			TEST_CHECK(!error);
			TEST_EQUAL(hash, expected_hash);
			++hashes_done;
			--outstanding;
		};

	io->async_hash(st,
		0_piece,
		{},
		disk_interface::sequential_access | disk_interface::volatile_read | disk_interface::v1_hash,
		hash_handler);
	io->async_release_files(st, [&] {
		release_done = true;
		--outstanding;
	});
	io->async_hash(st,
		0_piece,
		{},
		disk_interface::sequential_access | disk_interface::volatile_read | disk_interface::v1_hash,
		hash_handler);
	io->submit_jobs();

	time_point const end_time = clock_type::now() + seconds(10);
	while (outstanding > 0 && clock_type::now() < end_time)
	{
		ios.run_one_for(milliseconds(100));
		ios.restart();
	}

	TEST_EQUAL(outstanding, 0);
	TEST_EQUAL(hashes_done, 2);
	TEST_CHECK(release_done);
}

// TODO: 2 split this test up into smaller parts
template <typename StorageType>
void run_test()
{
	std::string const test_path = current_path();
	std::cout << "\n=== " << test_path << " ===\n" << std::endl;

	std::vector<char> piece0 = new_piece(piece_size);
	std::vector<char> piece1 = new_piece(piece_size);
	std::vector<char> piece2 = new_piece(piece_size);
	std::vector<char> piece3 = new_piece(piece_size);

	delete_dirs("temp_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("temp_storage/test1.tmp", 17);
	fs.emplace_back("temp_storage/test2.tmp", 612);
	fs.emplace_back("temp_storage/test3.tmp", 0);
	fs.emplace_back("temp_storage/test4.tmp", 0);
	fs.emplace_back("temp_storage/test5.tmp", 3253);
	fs.emplace_back("temp_storage/test6.tmp", 841);
	int const last_file_size = 4 * int(piece_size) - (17 + 612 + 3253 + 841);
	fs.emplace_back("temp_storage/test7.tmp", last_file_size);

	// File layout
	// +-+--+++-------+-------+----------------------------------------------------------------------------------------+
	// |1| 2||| file5 | file6 | file7                                                                                  |
	// +-+--+++-------+-------+----------------------------------------------------------------------------------------+
	// |                           |                           |                           |                           |
	// | piece 0                   | piece 1                   | piece 2                   | piece 3                   |

	lt::create_torrent t(std::move(fs), piece_size, create_torrent::v1_only);
	TEST_CHECK(t.num_pieces() == 4);
	t.set_hash(0_piece, hasher(piece0).final());
	t.set_hash(1_piece, hasher(piece1).final());
	t.set_hash(2_piece, hasher(piece2).final());
	t.set_hash(3_piece, hasher(piece3).final());

	std::shared_ptr<torrent_info const> info = load_torrent_buffer(bencode(t.generate())).ti;

	for (auto storage_mode : { storage_mode_sparse, storage_mode_allocate })
	{
		// run_storage_tests writes piece 0, 1 and 2. not 3
		run_storage_tests<StorageType>(info, storage_mode);

		// make sure the files have the correct size
		std::string const base = absolute("temp_storage");

		// these files should have been allocated as 0 size
		TEST_CHECK(exists(combine_path(base, "test3.tmp")));
		TEST_CHECK(exists(combine_path(base, "test4.tmp")));

		delete_dirs("temp_storage");
	}
}

namespace {
	void test_check_files_all_threads(
		check_files_flag_t const flags, lt::disk_io_constructor_type disk_io)
	{
		test_check_files(flags, disk_io);
		// posix_disk_io is single-threaded; the thread-count variants are redundant
		if (is_single_threaded_disk_io(disk_io)) return;
		test_check_files(flags, disk_io, 0, 1);
		test_check_files(flags, disk_io, 0, 2);
	}

	// end-to-end regression test, through the real disk_interface: a small,
	// non-piece-aligned, dont_download file with no data anywhere used to
	// make file_piece_range_exclusive() return an inverted range and hang
	// check_pieces() forever (see piece_range_short_file_owns_no_piece in
	// test_file_storage.cpp for the isolated case). This also exercises a
	// cleanly exclusive dont_download file to confirm check_pieces() still
	// clears the piece it alone owns.
	void test_check_pieces_dont_download(lt::disk_io_constructor_type const disk_constructor)
	{
		std::string const test_path = current_path();
		constexpr int piece_size_check = 16;
		error_code ec;
		delete_dirs("temp_storage");

		// piece 0: owned by "0" (present). piece 1: shared by "0" (tail),
		// "middle" (dont_download, absent, owns no piece exclusively, the
		// hang-prone layout) and "2" (present, head). piece 2: owned
		// exclusively by "soloprio" (dont_download, absent, cleanly aligned).
		std::vector<lt::create_file_entry> fs;
		fs.emplace_back("temp_storage/0", 20);
		fs.emplace_back("temp_storage/middle", 3);
		fs.emplace_back("temp_storage/2", 9);
		fs.emplace_back("temp_storage/soloprio", piece_size_check);

		std::vector<char> const data0 = new_piece(20);
		std::vector<char> const data2 = new_piece(9);

		lt::create_torrent t(std::move(fs), piece_size_check, lt::create_torrent::v1_only);
		for (piece_index_t i{0}; i < piece_index_t(t.num_pieces()); ++i)
			t.set_hash(i, sha1_hash::max());
		TEST_EQUAL(t.num_pieces(), 3);

		create_directory(combine_path(test_path, "temp_storage"), ec);
		if (ec)
			std::cout << "create_directory: " << ec.message() << std::endl;

		ofstream(combine_path(test_path, combine_path("temp_storage", "0")).c_str())
			.write(data0.data(), std::streamsize(data0.size()));
		ofstream(combine_path(test_path, combine_path("temp_storage", "2")).c_str())
			.write(data2.data(), std::streamsize(data2.size()));
		// "middle" and "soloprio" are deliberately never created

		std::shared_ptr<torrent_info const> info = load_torrent_buffer(bencode(t.generate())).ti;

		aux::session_settings sett;
		boost::asio::io_context ios;
		counters cnt;
		std::unique_ptr<disk_interface> io = disk_constructor(ios, sett, cnt);

		aux::vector<download_priority_t, file_index_t> priorities;
		priorities.resize(std::size_t(info->num_files()), 1_pri);
		priorities[1_file] = dont_download; // "middle"
		priorities[3_file] = dont_download; // "soloprio"

		renamed_files rf;
		storage_params p{info->layout(),
			rf,
			test_path,
			{},
			storage_mode_sparse,
			priorities,
			sha1_hash{},
			info->v1(),
			info->v2()};

		auto st = io->new_torrent(std::move(p), std::shared_ptr<void>());

		bool done = false;
		bool oversized = false;
		add_torrent_params frd;
		aux::vector<std::string, file_index_t> links;
		lt::typed_bitfield<lt::piece_index_t> checked_pieces;
		io->async_check_files(st,
			&frd,
			links,
			std::bind(&on_check_resume_data, _1, _2, _3, &done, &oversized, &checked_pieces));
		io->submit_jobs();
		ios.restart();
		run_until(ios, done);

		TEST_EQUAL(checked_pieces.size(), info->num_pieces());
		TEST_CHECK(checked_pieces.get_bit(0_piece)); // "0" is present
		TEST_CHECK(checked_pieces.get_bit(1_piece)); // shared; nothing proves it's absent
		TEST_CHECK(!checked_pieces.get_bit(2_piece)); // "soloprio" owns it alone, absent everywhere

		io->abort(true);
		delete_dirs("temp_storage");
	}
} // anonymous namespace

TORRENT_TEST_DISK_IO(check_files_sparse)
{
	test_check_files_all_threads(sparse | zero_prio, disk_io);
}

TORRENT_TEST_DISK_IO(check_files_oversized_zero_prio)
{
	test_check_files_all_threads(sparse | zero_prio | test_oversized, disk_io);
}

TORRENT_TEST_DISK_IO(check_files_oversized)
{
	test_check_files_all_threads(sparse | test_oversized, disk_io);
}

TORRENT_TEST_DISK_IO(check_files_allocate) { test_check_files_all_threads(zero_prio, disk_io); }

TORRENT_TEST_DISK_IO(check_pieces_dont_download) { test_check_pieces_dont_download(disk_io); }

namespace {
// synchronously drives async_check_files() with no resume data, which is
// what makes the backend consult has_any_file() to decide whether a
// full recheck is needed.
status_t run_check_files(lt::disk_interface& io, lt::io_context& ios, lt::storage_holder const& st)
{
	status_t result{};
	bool done = false;
	add_torrent_params frd;
	aux::vector<std::string, file_index_t> links;
	io.async_check_files(st,
		&frd,
		links,
		[&](status_t const s, storage_error const& e, typed_bitfield<piece_index_t>) {
			result = s;
			TEST_CHECK(!e);
			done = true;
		});
	io.submit_jobs();
	ios.restart();
	run_until(ios, done);
	return result;
}

// seeds the part file with `data` for `piece`, through a throwaway
// disk_interface, while `priorities` keeps that piece's file from ever
// being created at its real path.
void seed_partfile_piece(lt::disk_io_constructor_type const disk_constructor,
	std::shared_ptr<torrent_info const> const& info,
	aux::vector<download_priority_t, file_index_t> const& priorities,
	std::string const& test_path,
	piece_index_t const piece,
	lt::span<char const> data)
{
	aux::session_settings sett;
	boost::asio::io_context ios;
	counters cnt;
	std::unique_ptr<disk_interface> io = disk_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });

	renamed_files rf;
	storage_params p{info->layout(),
		rf,
		test_path,
		{},
		storage_mode_sparse,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()};
	storage_holder st = io->new_torrent(std::move(p), std::shared_ptr<void>());

	run_check_files(*io, ios, st);

	bool done = false;
	io->async_write(st,
		lt::peer_request{piece, 0, int(data.size())},
		data.data(),
		{},
		[&done](storage_error const& e) {
			TEST_CHECK(!e);
			done = true;
		});
	io->submit_jobs();
	ios.restart();
	run_until(ios, done);

	st.reset();
}

// a dont_download file whose real path exists but is empty (e.g. a
// truncated placeholder) must still be routed through the part file if
// that's where its data actually lives, consistently across all three
// storage backends.
void test_read_dont_download_empty_placeholder(lt::disk_io_constructor_type const disk_constructor)
{
	std::string const test_path = current_path();
	constexpr int piece_size_check = 16;
	error_code ec;
	delete_dirs("temp_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("temp_storage/dontdownload", piece_size_check);

	std::vector<char> const data0 = new_piece(piece_size_check);

	lt::create_torrent t(std::move(fs), piece_size_check, lt::create_torrent::v1_only);
	t.set_hash(0_piece, sha1_hash::max());
	TEST_EQUAL(t.num_pieces(), 1);

	create_directory(combine_path(test_path, "temp_storage"), ec);
	if (ec)
		std::cout << "create_directory: " << ec.message() << std::endl;

	std::shared_ptr<torrent_info const> info = load_torrent_buffer(bencode(t.generate())).ti;

	aux::vector<download_priority_t, file_index_t> priorities;
	priorities.resize(std::size_t(info->num_files()), dont_download);

	// populate the part file with the only piece, while the file
	// doesn't exist at its real path at all.
	seed_partfile_piece(disk_constructor, info, priorities, test_path, 0_piece, data0);

	// a 0-byte placeholder now sits at the file's real path, as if it
	// had been preallocated or truncated externally, while its actual
	// data still lives in the part file written above.
	ofstream(combine_path(test_path, combine_path("temp_storage", "dontdownload")).c_str());

	aux::session_settings sett;
	boost::asio::io_context ios;
	counters cnt;
	std::unique_ptr<disk_interface> io = disk_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called. The explicit abort()
	// below still has to stay, since the files have to be closed before
	// delete_dirs() removes them
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	renamed_files rf;
	storage_params p{info->layout(),
		rf,
		test_path,
		{},
		storage_mode_sparse,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()};
	storage_holder st = io->new_torrent(std::move(p), std::shared_ptr<void>());

	run_check_files(*io, ios, st);

	bool done = false;
	io->async_read(st,
		lt::peer_request{0_piece, 0, piece_size_check},
		[&](lt::disk_buffer_holder h, storage_error const& e) {
			TEST_CHECK(!e);
			if (!e)
			{
				TEST_CHECK(lt::span<char const>(h.data(), piece_size_check)
					== lt::span<char const>(data0.data(), piece_size_check));
			}
			done = true;
		});
	io->submit_jobs();
	ios.restart();
	run_until(ios, done);

	st.reset();
	io->abort(true);
	delete_dirs("temp_storage");
}

// a torrent whose only on-disk data lives in the part file must still
// trigger a full recheck, consistently across all three storage
// backends.
void test_has_any_file_partfile_only(lt::disk_io_constructor_type const disk_constructor)
{
	std::string const test_path = current_path();
	constexpr int piece_size_check = 16;
	error_code ec;
	delete_dirs("temp_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("temp_storage/dontdownload", piece_size_check);

	std::vector<char> const data0 = new_piece(piece_size_check);

	lt::create_torrent t(std::move(fs), piece_size_check, lt::create_torrent::v1_only);
	t.set_hash(0_piece, sha1_hash::max());
	TEST_EQUAL(t.num_pieces(), 1);

	create_directory(combine_path(test_path, "temp_storage"), ec);
	if (ec)
		std::cout << "create_directory: " << ec.message() << std::endl;

	std::shared_ptr<torrent_info const> info = load_torrent_buffer(bencode(t.generate())).ti;

	aux::vector<download_priority_t, file_index_t> priorities;
	priorities.resize(std::size_t(info->num_files()), dont_download);

	// write the file's only piece while its priority is 0, so it's
	// routed into the part file; the file never exists at its real path.
	seed_partfile_piece(disk_constructor, info, priorities, test_path, 0_piece, data0);

	TEST_CHECK(!exists(combine_path(combine_path(test_path, "temp_storage"), "dontdownload")));

	// fresh disk_interface, no resume data. the only evidence this
	// torrent has any data at all is the part file.
	aux::session_settings sett;
	boost::asio::io_context ios;
	counters cnt;
	std::unique_ptr<disk_interface> io = disk_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called. The explicit abort()
	// below still has to stay, since the files have to be closed before
	// delete_dirs() removes them
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	renamed_files rf;
	storage_params p{info->layout(),
		rf,
		test_path,
		{},
		storage_mode_sparse,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()};
	storage_holder st = io->new_torrent(std::move(p), std::shared_ptr<void>());

	status_t const status = run_check_files(*io, ios, st);

	TEST_CHECK(status & lt::disk_status::need_full_check);

	st.reset();
	io->abort(true);
	delete_dirs("temp_storage");
}
} // anonymous namespace

TORRENT_TEST_DISK_IO(read_dont_download_empty_placeholder)
{
	test_read_dont_download_empty_placeholder(disk_io);
}

TORRENT_TEST_DISK_IO(has_any_file_partfile_only) { test_has_any_file_partfile_only(disk_io); }

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(test_pre_allocate_mmap) { test_pre_allocate<mmap_storage>(); }
#endif

#if defined __SANITIZE_THREAD__
#define TEST_THREAD_SANITIZER 1
#elif defined __has_feature
#if __has_feature(thread_sanitizer)
#define TEST_THREAD_SANITIZER 1
#endif
#endif

// _FORTIFY_SOURCE turns try_signal's siglongjmp() into __longjmp_chk(), which
// TSan doesn't intercept. TSan would then consider the thread to never leave
// the SIGBUS handler, and report every subsequent allocation
#if TORRENT_HAVE_MMAP && !(defined TEST_THREAD_SANITIZER && defined _FORTIFY_SOURCE)
// a file that was deleted or truncated after mmap_storage created it is
// shorter than its write mapping, writing to it must resize it rather than
// fail with SIGBUS
TORRENT_TEST(mmap_write_to_shrunk_file)
{
	std::string const test_path = absolute("mmap_shrunk_file_test_path");
	delete_dirs(combine_path(test_path, "temp_storage"));
	auto const cleanup =
		lt::aux::scope_end([&] { delete_dirs(combine_path(test_path, "temp_storage")); });

	aux::session_settings set;
	set.set_int(settings_pack::mmap_file_size_cutoff, 0);
	set.set_int(settings_pack::disk_write_mode, settings_pack::always_mmap_write);

	std::vector<char> buf;
	aux::file_view_pool fp;
	auto const storage = setup_torrent<mmap_storage>(fp, buf, test_path, set);
	auto const& s = storage.first;
	file_storage const& fs = storage.second->layout();
	std::string const path = combine_path(test_path, fs.file_path(0_file));
	std::int64_t const size = fs.file_size(0_file);
	TEST_CHECK(fs.piece_length() < size);

	std::vector<char> piece0 = new_piece(std::size_t(fs.piece_length()));
	std::vector<char> piece1 = new_piece(std::size_t(fs.piece_length()));

	auto const check_file = [&] {
		file_status st;
		error_code ec;
		stat_file(path, &st, ec);
		TEST_CHECK(!ec);
		TEST_EQUAL(st.file_size, size);

		std::vector<char> out(piece1.size());
		storage_error se;
		int const ret = read(s, set, out, 1_piece, 0, aux::open_mode::read_only, se);
		if (se)
			print_error("read", ret, se);
		TEST_EQUAL(ret, int(out.size()));
		TEST_CHECK(out == piece1);
	};

	storage_error se;
	int ret = write(s, set, piece0, 0_piece, 0, aux::open_mode::write, se);
	if (se)
		print_error("write", ret, se);
	TEST_EQUAL(ret, int(piece0.size()));

	// deleted while closed. Recreating it on open won't resize it
	release_files(s, se);
	error_code ec;
	remove(path, ec);
	TEST_CHECK(!ec);

	ret = write(s, set, piece1, 1_piece, 0, aux::open_mode::write, se);
	if (se)
		print_error("write", ret, se);
	TEST_EQUAL(ret, int(piece1.size()));
	TEST_CHECK(!se);
	check_file();

	// truncated while the mapping is still open
	ret = write(s, set, piece1, 1_piece, 0, aux::open_mode::write, se);
	TEST_EQUAL(ret, int(piece1.size()));
	std::ofstream(path, std::ios::binary | std::ios::trunc);

	ret = write(s, set, piece1, 1_piece, 0, aux::open_mode::write, se);
	if (se)
		print_error("write", ret, se);
	TEST_EQUAL(ret, int(piece1.size()));
	TEST_CHECK(!se);
	check_file();

	release_files(s, se);
}
#endif
#ifndef TORRENT_WINDOWS
TORRENT_TEST(test_pre_allocate_pread) { test_pre_allocate<pread_storage>(); }
#endif

// posix_storage is meant to only use the most portable API for disk I/O, and so
// doesn't support pre-allocating files
/*
TORRENT_TEST(test_pre_allocate_posix)
{
	test_pre_allocate<posix_storage>();
}
*/

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(rename_mmap_disk_io) { test_rename<mmap_storage>(current_path()); }

TORRENT_TEST(remove_mmap_disk_io) { test_remove<mmap_storage>(current_path()); }
#endif

TORRENT_TEST(rename_posix_disk_io) { test_rename<posix_storage>(current_path()); }

TORRENT_TEST(remove_posix_disk_io) { test_remove<posix_storage>(current_path()); }

TORRENT_TEST(rename_pread_disk_io) { test_rename<pread_storage>(current_path()); }

TORRENT_TEST_DISK_IO(rename_to_existing) { test_rename_to_existing(current_path(), disk_io); }

TORRENT_TEST(remove_pread_disk_io) { test_remove<pread_storage>(current_path()); }

TORRENT_TEST(pread_issue_read_ahead)
{
	std::string const test_path = current_path();
	delete_dirs(combine_path(test_path, "temp_storage"));

	aux::session_settings set;
	aux::file_pool fp;
	std::vector<char> buf;
	auto [s, info] = setup_torrent<pread_storage>(fp, buf, test_path, set);

	// unlike the per-job advise it normally rides along with,
	// issue_read_ahead() opens the file itself; calling it before the
	// file has ever been touched must not crash
	s->issue_read_ahead(set, 0_piece, {0, 1}, aux::open_mode::read_only);

	std::vector<char> piece0 = new_piece(0x4000);
	span<char> const piece0_span(piece0.data(), std::ptrdiff_t(piece0.size()));
	storage_error ec;
	write(s, set, piece0_span, 0_piece, 0, aux::open_mode::write, ec);
	TEST_CHECK(!ec);

	// and calling it again once the file is open and holds real data
	// must not disturb a subsequent read of that same data
	s->issue_read_ahead(set, 0_piece, {0, 1}, aux::open_mode::read_only);

	std::vector<char> read_buf(0x4000);
	span<char> const read_buf_span(read_buf.data(), std::ptrdiff_t(read_buf.size()));
	read(s, set, read_buf_span, 0_piece, 0, aux::open_mode::read_only, ec);
	TEST_CHECK(!ec);
	TEST_CHECK(read_buf == piece0);

	release_files(s, ec);
	TEST_CHECK(!ec);
}

// tick() runs on a disk thread outside the job fence, so it can race the jobs
// that create and destroy the part file. Drive both sides from separate
// threads so thread sanitizer gets to see any unsynchronized access
template <typename StorageType>
void test_tick_partfile_race(std::string const& test_path)
{
	delete_dirs(combine_path(test_path, "temp_storage"));

	std::vector<char> buf;
	typename file_pool_type<StorageType>::type fp;
	aux::session_settings set;
	auto info = setup_torrent_info(buf);

	// a skipped file that doesn't exist on disk makes the storage use a part file
	aux::vector<download_priority_t, file_index_t> priorities{lt::dont_download};
	renamed_files rf;
	storage_params p{info->layout(),
		rf,
		test_path,
		{},
		storage_mode_sparse,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()};
	auto s = make_storage<StorageType>(p, fp);
	storage_error se;
	s->initialize(set, se);
	TEST_CHECK(!se.ec);

	std::atomic<bool> done{false};
	std::thread ticker([&] {
		while (!done)
			s->tick();
	});

	// set_file_priority() recreates the part file even with unchanged
	// priorities, so each iteration is one destroy and one create
	for (int i = 0; i < 200; ++i)
	{
		s->delete_files(session::delete_files, se);
		s->set_file_priority(set, priorities, se);
		TEST_CHECK(!se.ec);
	}
	done = true;
	ticker.join();
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(tick_partfile_race_mmap) { test_tick_partfile_race<mmap_storage>(current_path()); }
#endif

#ifndef TORRENT_WINDOWS
TORRENT_TEST(tick_partfile_race_pread) { test_tick_partfile_race<pread_storage>(current_path()); }
#endif

#if TORRENT_HAS_SYMLINK
// builds and loads a torrent for a symlink test. Piece hashes are
// arbitrary: these tests never exercise piece verification, only on-disk
// symlink handling.
lt::add_torrent_params load_symlink_torrent(std::vector<lt::create_file_entry> fs)
{
	lt::create_torrent t(std::move(fs), 0x4000, create_torrent::v1_only | create_torrent::symlinks);
	for (auto const i : t.piece_range())
		t.set_hash(i, sha1_hash::max());
	return load_torrent_buffer(t.generate_buf());
}

// adds the torrent to storage and waits for the initial check to complete,
// which is also what materializes any declared symlinks on disk (see
// initialize_storage() in storage_utils.cpp). Common setup shared by all
// symlink tests below.
lt::storage_holder add_symlink_torrent(disk_interface& io,
	boost::asio::io_context& ios,
	lt::add_torrent_params const& atp,
	std::string const& test_path)
{
	renamed_files rf;
	rf.import_filenames(atp.ti->layout(), atp.renamed_files);
	rf.import_path_elements(atp.ti->layout(), atp.renamed_path_elements);
	aux::vector<download_priority_t, file_index_t> priorities;
	storage_params p{atp.ti->layout(),
		rf,
		test_path,
		{},
		storage_mode_sparse,
		priorities,
		sha1_hash{},
		atp.ti->v1(),
		atp.ti->v2()};
	lt::storage_holder st = io.new_torrent(std::move(p), std::shared_ptr<void>());

	bool done = false;
	bool oversized = false;
	add_torrent_params frd;
	aux::vector<std::string, file_index_t> links;
	io.async_check_files(
		st, &frd, links, std::bind(&on_check_resume_data, _1, _2, _3, &done, &oversized, nullptr));
	io.submit_jobs();
	ios.restart();
	run_until(ios, done);

	return st;
}

// releases file handles and aborts the disk I/O object. Common teardown
// shared by all symlink tests below.
void close_symlink_torrent(
	disk_interface& io, lt::storage_holder const& st, boost::asio::io_context& ios)
{
	bool release_done = false;
	io.async_release_files(st, [&] { release_done = true; });
	io.submit_jobs();
	ios.restart();
	run_until(ios, release_done);

	io.abort(true);
}

// sanitize_symlinks() rewrites a symlink whose target does not name any file
// in the torrent to point to itself (see TORRENT_TEST(sanitize_symlinks) in
// test_file_storage.cpp). rename_file()'s existence check must not follow the
// final symlink component, since stat() on a self-referencing symlink fails
// with ELOOP, indistinguishable from a real error.
TORRENT_TEST_DISK_IO(rename_self_referencing_symlink)
{
	std::string const test_path = current_path();
	delete_dirs("symlink_rename_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("symlink_rename_storage/data", 0x4000);
	fs.emplace_back(
		"symlink_rename_storage/link", 0, file_storage::flag_symlink, 0, "nonexistent-file");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));

	// the invalid target must have been sanitized into a self-reference
	TEST_EQUAL(atp.ti->layout().symlink(1_file), combine_path("symlink_rename_storage", "link"));

	boost::asio::io_context ios;
	counters cnt;
	aux::session_settings sett;
	std::unique_ptr<disk_interface> io = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called, which
	// close_symlink_torrent() below only does on the non-throwing path
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	lt::storage_holder st = add_symlink_torrent(*io, ios, atp, test_path);

	bool rename_done = false;
	storage_error rename_error;
	io->async_rename_file(st,
		1_file,
		combine_path("symlink_rename_storage", "renamed-link"),
		[&](std::string const&, file_index_t, storage_error const& e) {
			rename_error = e;
			rename_done = true;
		});
	io->submit_jobs();
	ios.restart();
	run_until(ios, rename_done);

	// renaming the symlink entry itself must succeed regardless of what it
	// points to, just like renaming any other file
	TEST_CHECK(!rename_error);

	std::string const new_link_path =
		combine_path(test_path, combine_path("symlink_rename_storage", "renamed-link"));
	std::array<char, 512> buf;
	TEST_CHECK(::readlink(new_link_path.c_str(), buf.data(), buf.size()) > 0);

	close_symlink_torrent(*io, st, ios);
}

// renames a symlink whose target is a real sibling file (not dangling, not
// self-referencing), within the same directory. The link must survive as a
// symlink (not get dereferenced into a copy of its target) and keep
// resolving correctly afterwards. This only exercises the primary rename()
// path (same filesystem); there is no portable way in this test suite to
// force the EXDEV fallback (the copy_file()/create_symlink() branch in
// aux::rename_file()), so that branch has no coverage here.
TORRENT_TEST_DISK_IO(rename_valid_symlink)
{
	std::string const test_path = current_path();
	delete_dirs("symlink_rename_valid");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("symlink_rename_valid/sub/data", 0x4000);
	fs.emplace_back("symlink_rename_valid/sub/link", 0, file_storage::flag_symlink, 0, "sub/data");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));

	// a valid target naming a real sibling is left untouched by
	// sanitize_symlinks()
	TEST_EQUAL(atp.ti->layout().symlink(1_file),
		combine_path("symlink_rename_valid", combine_path("sub", "data")));

	error_code ec;
	std::string const sub_dir =
		combine_path(test_path, combine_path("symlink_rename_valid", "sub"));
	create_directories(sub_dir, ec);
	TEST_CHECK(!ec);
	{
		std::ofstream file(combine_path(sub_dir, "data").c_str());
		file.write("x", 1);
	}

	boost::asio::io_context ios;
	counters cnt;
	aux::session_settings sett;
	std::unique_ptr<disk_interface> io = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called, which
	// close_symlink_torrent() below only does on the non-throwing path
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	lt::storage_holder st = add_symlink_torrent(*io, ios, atp, test_path);

	bool rename_done = false;
	storage_error rename_error;
	io->async_rename_file(st,
		1_file,
		combine_path("symlink_rename_valid", combine_path("sub", "renamed-link")),
		[&](std::string const&, file_index_t, storage_error const& e) {
			rename_error = e;
			rename_done = true;
		});
	io->submit_jobs();
	ios.restart();
	run_until(ios, rename_done);

	TEST_CHECK(!rename_error);

	std::string const new_link_path = combine_path(sub_dir, "renamed-link");

	// the link itself must still be a symlink, not a copy of the target
	file_status link_stat;
	error_code stat_ec;
	stat_file(new_link_path, &link_stat, stat_ec, dont_follow_links);
	TEST_CHECK(!stat_ec);
	TEST_CHECK(bool(link_stat.mode & file_status::symlink));

	// and it must still resolve to the sibling "data" file
	TEST_CHECK(exists(new_link_path));

	close_symlink_torrent(*io, st, ios);
}

// async_delete_files() (session_handle::delete_files) removes each
// file_storage entry directly via remove() (plain unlink(), never following
// the final symlink component), so a dangling or self-referencing symlink
// target doesn't affect it. These are regression tests for that.
void test_delete_files(lt::disk_io_constructor_type const disk_io,
	lt::add_torrent_params const& atp,
	std::string const& test_path,
	std::string const& dir_name)
{
	boost::asio::io_context ios;
	counters cnt;
	aux::session_settings sett;
	std::unique_ptr<disk_interface> io = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called, which
	// close_symlink_torrent() below only does on the non-throwing path
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	lt::storage_holder st = add_symlink_torrent(*io, ios, atp, test_path);

	bool delete_done = false;
	storage_error delete_error;
	io->async_delete_files(st, session::delete_files, [&](storage_error const& e) {
		delete_error = e;
		delete_done = true;
	});
	io->submit_jobs();
	ios.restart();
	run_until(ios, delete_done);

	TEST_CHECK(!delete_error);
	TEST_CHECK(!exists(combine_path(test_path, dir_name)));

	close_symlink_torrent(*io, st, ios);
}

// a symlink whose target names a real sibling ends up dangling if that
// sibling gets deduplication-renamed
TORRENT_TEST_DISK_IO(delete_files_dangling_symlink)
{
	std::string const test_path = current_path();
	delete_dirs("symlink_delete_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("symlink_delete_storage/temporary.txt", 0x4000);
	fs.emplace_back("symlink_delete_storage/Temporary.txt", 0x4000);
	fs.emplace_back(
		"symlink_delete_storage/link", 0, file_storage::flag_symlink, 0, "Temporary.txt");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	// the case-insensitive collision between file 0 and file 1 is resolved
	// by path_sanitize_flags::deduplicate_per_directory (on by default, see
	// aux::resolve_directory_duplicates()), landing in renamed_path_elements
	// rather than renamed_files
	path_index_t const leaf = atp.ti->layout().file_path_element(1_file);
	auto const it = atp.renamed_path_elements.find(leaf);
	TEST_CHECK(it != atp.renamed_path_elements.end());

	// the symlink's target text ("Temporary.txt") resolves, during
	// parsing, to that same leaf's path_index_t (see resolve_symlinks()
	// in torrent_info.cpp), so the rename above must be reflected in the
	// symlink's target too, not just in file 1's own path
	if (it != atp.renamed_path_elements.end())
	{
		renamed_files rf;
		rf.import_path_elements(atp.ti->layout(), atp.renamed_path_elements);
		filenames const names(atp.ti->layout(), rf);
		TEST_EQUAL(names.symlink(2_file), combine_path("symlink_delete_storage", it->second));
	}

	test_delete_files(disk_io, atp, test_path, "symlink_delete_storage");
}

// an invalid target (one that names no sibling at all) gets sanitized by
// sanitize_symlinks() into a self-reference (see
// TORRENT_TEST(sanitize_symlinks) in test_file_storage.cpp)
TORRENT_TEST_DISK_IO(delete_files_self_referencing_symlink)
{
	std::string const test_path = current_path();
	delete_dirs("symlink_delete_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("symlink_delete_storage/data", 0x4000);
	fs.emplace_back(
		"symlink_delete_storage/link", 0, file_storage::flag_symlink, 0, "nonexistent-file");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	TEST_EQUAL(atp.ti->layout().symlink(1_file), combine_path("symlink_delete_storage", "link"));

	test_delete_files(disk_io, atp, test_path, "symlink_delete_storage");
}

// an invalid (self-referencing, see rename_self_referencing_symlink) symlink
// entry must not fail the move for the rest of the torrent: the real
// sibling file still gets relocated, and the move as a whole reports
// success.
TORRENT_TEST_DISK_IO(move_storage_self_referencing_symlink)
{
	std::string const test_path = current_path();
	std::string const new_test_path = absolute("symlink_move_self_dest");
	delete_dirs("symlink_move_self");
	delete_dirs(new_test_path);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("symlink_move_self/data", 0x4000);
	fs.emplace_back("symlink_move_self/link", 0, file_storage::flag_symlink, 0, "nonexistent-file");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));

	// the invalid target must have been sanitized into a self-reference
	TEST_EQUAL(atp.ti->layout().symlink(1_file), combine_path("symlink_move_self", "link"));

	error_code ec;
	std::string const src_dir = combine_path(test_path, "symlink_move_self");
	create_directories(src_dir, ec);
	TEST_CHECK(!ec);
	{
		std::ofstream file(combine_path(src_dir, "data").c_str());
		file.write("x", 1);
	}

	boost::asio::io_context ios;
	counters cnt;
	aux::session_settings sett;
	std::unique_ptr<disk_interface> io = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called, which
	// close_symlink_torrent() below only does on the non-throwing path
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	lt::storage_holder st = add_symlink_torrent(*io, ios, atp, test_path);

	bool move_done = false;
	storage_error move_error;
	io->async_move_storage(st,
		new_test_path,
		move_flags_t::always_replace_files,
		[&](status_t, std::string const&, storage_error const& e) {
			move_error = e;
			move_done = true;
		});
	io->submit_jobs();
	ios.restart();
	run_until(ios, move_done);

	TEST_CHECK(!move_error);

	// the real sibling file was relocated normally
	TEST_CHECK(exists(combine_path(new_test_path, combine_path("symlink_move_self", "data"))));

	// the symlink entry itself was relocated too, regardless of what (if
	// anything) it resolves to
	std::string const new_link_path =
		combine_path(new_test_path, combine_path("symlink_move_self", "link"));
	std::array<char, 512> buf;
	TEST_CHECK(::readlink(new_link_path.c_str(), buf.data(), buf.size()) > 0);

	close_symlink_torrent(*io, st, ios);
}

// moves a torrent containing a symlink whose target is a real sibling file.
// Both files end up relocated under the new save_path, and the symlink must
// still resolve to the sibling afterwards. Like rename_valid_symlink, this
// only exercises the primary move_file() (rename()) path; there is no
// portable way in this test suite to force the EXDEV fallback in
// aux::move_storage(), so that branch (with the mismatching_file_type check
// and the create_symlink() target computation) has no coverage here.
TORRENT_TEST_DISK_IO(move_storage_with_symlink)
{
	std::string const test_path = current_path();
	std::string const new_test_path = absolute("symlink_move_storage_dest");
	delete_dirs("symlink_move_storage");
	delete_dirs(new_test_path);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("symlink_move_storage/data", 0x4000);
	fs.emplace_back("symlink_move_storage/link", 0, file_storage::flag_symlink, 0, "data");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	TEST_EQUAL(atp.ti->layout().symlink(1_file), combine_path("symlink_move_storage", "data"));

	error_code ec;
	std::string const src_dir = combine_path(test_path, "symlink_move_storage");
	create_directories(src_dir, ec);
	TEST_CHECK(!ec);
	{
		std::ofstream file(combine_path(src_dir, "data").c_str());
		file.write("x", 1);
	}

	boost::asio::io_context ios;
	counters cnt;
	aux::session_settings sett;
	std::unique_ptr<disk_interface> io = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called, which
	// close_symlink_torrent() below only does on the non-throwing path
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	lt::storage_holder st = add_symlink_torrent(*io, ios, atp, test_path);

	bool move_done = false;
	storage_error move_error;
	io->async_move_storage(st,
		new_test_path,
		move_flags_t::always_replace_files,
		[&](status_t, std::string const&, storage_error const& e) {
			move_error = e;
			move_done = true;
		});
	io->submit_jobs();
	ios.restart();
	run_until(ios, move_done);

	TEST_CHECK(!move_error);

	std::string const new_data_path =
		combine_path(new_test_path, combine_path("symlink_move_storage", "data"));
	std::string const new_link_path =
		combine_path(new_test_path, combine_path("symlink_move_storage", "link"));

	TEST_CHECK(exists(new_data_path));

	// the link itself must still be a symlink, not a copy of the target
	file_status link_stat;
	error_code stat_ec;
	stat_file(new_link_path, &link_stat, stat_ec, dont_follow_links);
	TEST_CHECK(!stat_ec);
	TEST_CHECK(bool(link_stat.mode & file_status::symlink));

	// and it must still resolve to the sibling "data" file, now relocated
	// alongside it
	TEST_CHECK(exists(new_link_path));

	close_symlink_torrent(*io, st, ios);
}
#endif // TORRENT_HAS_SYMLINK

void test_fastresume(bool const test_deprecated)
{
	std::string test_path = current_path();
	error_code ec;
	std::cout << "\n\n=== test fastresume ===" << std::endl;
	delete_dirs("tmp1");

	create_directory(combine_path(test_path, "tmp1"), ec);
	if (ec) std::cout << "create_directory '" << combine_path(test_path, "tmp1")
		<< "': " << ec.message() << std::endl;
	ofstream file(combine_path(test_path, "tmp1/temporary").c_str());
	add_torrent_params atp = ::create_torrent(&file);
	file.close();
	TEST_CHECK(exists(absolute("tmp1/temporary")));
	if (!exists(absolute("tmp1/temporary")))
		return;

	entry resume;
	{
		settings_pack pack = settings();
		lt::session ses(pack);

		add_torrent_params p = atp;
		p.save_path = combine_path(test_path, "tmp1");
		p.storage_mode = storage_mode_sparse;
		error_code ignore;
		torrent_handle h = ses.add_torrent(std::move(p), ignore);

		torrent_status s = h.status();
		TEST_CHECK(exists(combine_path(s.save_path, "temporary")));
		if (!exists(combine_path(s.save_path, "temporary")))
			return;

		for (int i = 0; i < 50; ++i)
		{
			print_alerts(ses, "ses");
			s = h.status();
			std::cout << "progress: " << s.progress << std::endl;
			if (s.progress == 1.0f)
			{
				std::cout << "progress: 1.0f" << std::endl;
				break;
			}
			std::this_thread::sleep_for(lt::milliseconds(100));
		}

		// the whole point of the test is to have a resume
		// data which expects the file to exist in full. If
		// we failed to do that, we might as well abort
		TEST_EQUAL(int(s.progress * 1000), 1000);
		if (s.progress != 1.0f)
			return;

		h.save_resume_data();
		alert const* ra = wait_for_alert(ses, save_resume_data_alert::alert_type);
		TEST_CHECK(ra);
		if (ra) resume = write_resume_data(alert_cast<save_resume_data_alert>(ra)->params);
		ses.remove_torrent(h, lt::session::delete_files);
		alert const* da = wait_for_alert(ses, torrent_deleted_alert::alert_type);
		TEST_CHECK(da);
	}
	TEST_CHECK(!exists(combine_path(test_path, combine_path("tmp1", "temporary"))));
	if (exists(combine_path(test_path, combine_path("tmp1", "temporary"))))
		return;

	std::cout << resume.to_string() << "\n";

	// make sure the fast resume check fails! since we removed the file
	{
		settings_pack pack = settings();
		lt::session ses(pack);

		std::vector<char> const resume_data = bencode(resume);

		add_torrent_params p;
		TORRENT_UNUSED(test_deprecated);
#if TORRENT_ABI_VERSION == 1
		if (test_deprecated)
		{
			p.resume_data = resume_data;
		}
		else
#endif
		{
			p = read_resume_data(resume_data);
		}

		p.flags &= ~torrent_flags::paused;
		p.flags &= ~torrent_flags::auto_managed;
		p.ti = atp.ti;
		p.save_path = combine_path(test_path, "tmp1");
		p.storage_mode = storage_mode_sparse;
		torrent_handle h = ses.add_torrent(std::move(p), ec);

		std::printf("expecting fastresume to be rejected because the files were removed");
		alert const* a = wait_for_alert(ses, fastresume_rejected_alert::alert_type
			, "ses");
		// we expect the fast resume to be rejected because the files were removed
		TEST_CHECK(alert_cast<fastresume_rejected_alert>(a) != nullptr);
	}
	delete_dirs("tmp1");
}

} // anonymous namespace

TORRENT_TEST(fastresume)
{
	test_fastresume(false);
}

#if TORRENT_ABI_VERSION == 1
TORRENT_TEST(fastresume_deprecated)
{
	test_fastresume(true);
}
#endif

TORRENT_TEST(fastresume_spanning_piece_missing_file)
{
	int const resume_piece_size = 0x4000;
	std::string const save_path = absolute("temp_storage_spanning_resume");
	delete_dirs(save_path);

	file_storage fs;
	fs.add_file_borrow({}, combine_path("test", "first"), resume_piece_size / 2);
	fs.add_file_borrow({}, combine_path("test", "missing"), resume_piece_size / 2);
	fs.add_file_borrow({}, combine_path("test", "unchecked"), resume_piece_size);
	fs.set_piece_length(resume_piece_size);
	fs.set_num_pieces(aux::calc_num_pieces(fs));

	error_code ec;
	create_directories(combine_path(save_path, "test"), ec);
	TEST_CHECK(!ec);

	std::ofstream file(fs.file_path(0_file, save_path).c_str());
	file.write("x", 1);
	file.close();

	add_torrent_params rd;
	rd.have_pieces.resize(fs.num_pieces(), false);
	rd.have_pieces.set_bit(0_piece);

	aux::vector<std::string, file_index_t> links;
	aux::vector<download_priority_t, file_index_t> priorities;
	aux::stat_cache stat;
	storage_error se;
	lt::renamed_files const rf;
	lt::filenames const fn(fs, rf);
	bool const valid = aux::verify_resume_data(rd, links, fn, priorities, stat, save_path, se);

	TEST_CHECK(!valid);
	TEST_EQUAL(se.ec, error_code(errors::mismatching_file_size));
	TEST_EQUAL(static_cast<int>(se.file()), 1);

	delete_dirs(save_path);
}

namespace {

bool partfile_true(file_index_t) { return true; }
bool partfile_false(file_index_t) { return false; }
std::function<bool(piece_index_t)> const no_partfile;

}

TORRENT_TEST(check_pieces)
{
	int const piece_size_check = 0x4000;
	std::string const save_path = absolute("temp_storage_check_pieces");
	delete_dirs(save_path);

	file_storage fs;
	// piece 0 is shared between "first" (present) and "missing" (absent);
	// since "missing" never exists on disk, piece 0 must be reported as
	// known-absent even though "first" is fully present
	fs.add_file_borrow({}, combine_path("test", "first"), piece_size_check / 2);
	fs.add_file_borrow({}, combine_path("test", "missing"), piece_size_check / 2);
	// piece 1 is owned exclusively by "unchecked", and is fully present
	fs.add_file_borrow({}, combine_path("test", "unchecked"), piece_size_check);
	// piece 2 is owned exclusively by "zeroprio", absent on disk, but has
	// zero priority, so whether it's known-absent depends on the part
	// file hooks
	fs.add_file_borrow({}, combine_path("test", "zeroprio"), piece_size_check);
	fs.set_piece_length(piece_size_check);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	TEST_EQUAL(fs.num_pieces(), 3);

	error_code ec;
	create_directories(combine_path(save_path, "test"), ec);
	TEST_CHECK(!ec);

	std::vector<char> const half_piece(std::size_t(piece_size_check / 2), 'x');
	std::vector<char> const full_piece(std::size_t(piece_size_check), 'x');
	ofstream(fs.file_path(0_file, save_path).c_str())
		.write(half_piece.data(), std::streamsize(half_piece.size()));
	ofstream(fs.file_path(2_file, save_path).c_str())
		.write(full_piece.data(), std::streamsize(full_piece.size()));
	// "missing" (file 1) and "zeroprio" (file 3) are deliberately never
	// created

	aux::vector<download_priority_t, file_index_t> priorities;
	priorities.resize(std::size_t(fs.num_files()), 1_pri);
	priorities[3_file] = dont_download;

	aux::stat_cache stat;
	lt::renamed_files const rf;
	lt::filenames const fn(fs, rf);

	{
		// redirected to a part file that isn't open: not proof of absence
		typed_bitfield<piece_index_t> const pieces =
			aux::check_pieces(fn, priorities, stat, save_path, partfile_true, no_partfile);

		TEST_EQUAL(pieces.size(), 3);
		TEST_CHECK(!pieces.get_bit(0_piece)); // "missing" clears the shared piece
		TEST_CHECK(pieces.get_bit(1_piece)); // "unchecked" is fully present
		TEST_CHECK(pieces.get_bit(2_piece)); // "zeroprio" is exempt, left unknown
	}

	{
		// redirected to a part file that doesn't hold the piece
		typed_bitfield<piece_index_t> const pieces = aux::check_pieces(
			fn, priorities, stat, save_path, partfile_true, [](piece_index_t) { return false; });

		TEST_CHECK(!pieces.get_bit(0_piece));
		TEST_CHECK(pieces.get_bit(1_piece));
		TEST_CHECK(!pieces.get_bit(2_piece));
	}

	{
		// redirected to a part file that does hold the piece
		typed_bitfield<piece_index_t> const pieces = aux::check_pieces(
			fn, priorities, stat, save_path, partfile_true, [](piece_index_t) { return true; });

		TEST_CHECK(!pieces.get_bit(0_piece));
		TEST_CHECK(pieces.get_bit(1_piece));
		TEST_CHECK(pieces.get_bit(2_piece));
	}

	{
		// not redirected to a part file: stat'ed at its expected path like
		// any other file, and it's not there
		typed_bitfield<piece_index_t> const pieces =
			aux::check_pieces(fn, priorities, stat, save_path, partfile_false, no_partfile);

		TEST_CHECK(!pieces.get_bit(0_piece));
		TEST_CHECK(pieces.get_bit(1_piece));
		TEST_CHECK(!pieces.get_bit(2_piece));
	}

	delete_dirs(save_path);
}

TORRENT_TEST(check_pieces_pad_file)
{
	int const piece_size_check = 0x4000;
	std::string const save_path = absolute("temp_storage_check_pieces_pad_file");
	delete_dirs(save_path);

	file_storage fs;
	// the piece is complete once "real" is on disk; the pad file is
	// never created on disk at all, and must not make the piece look
	// incomplete
	fs.add_file_borrow({}, combine_path("test", "real"), piece_size_check / 2);
	fs.add_file_borrow(
		{}, combine_path("test", "pad"), piece_size_check / 2, file_storage::flag_pad_file);
	fs.set_piece_length(piece_size_check);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	TEST_EQUAL(fs.num_pieces(), 1);

	error_code ec;
	create_directories(combine_path(save_path, "test"), ec);
	TEST_CHECK(!ec);

	std::vector<char> const half_piece(std::size_t(piece_size_check / 2), 'x');
	ofstream(fs.file_path(0_file, save_path).c_str())
		.write(half_piece.data(), std::streamsize(half_piece.size()));
	// "pad" (file 1) is deliberately never created

	aux::vector<download_priority_t, file_index_t> priorities;
	aux::stat_cache stat;
	lt::renamed_files const rf;
	lt::filenames const fn(fs, rf);
	typed_bitfield<piece_index_t> const pieces =
		aux::check_pieces(fn, priorities, stat, save_path, partfile_true, no_partfile);

	TEST_EQUAL(pieces.size(), 1);
	TEST_CHECK(pieces.get_bit(0_piece));

	delete_dirs(save_path);
}

TORRENT_TEST(check_pieces_truncated)
{
	int const piece_size_check = 0x4000;
	std::string const save_path = absolute("temp_storage_check_pieces_truncated");
	delete_dirs(save_path);

	file_storage fs;
	// "short" spans pieces 0-2 but is only truncated to 1.5 pieces on
	// disk: piece 0 is fully covered, piece 1 is only half covered (so
	// it must still be cleared, along with piece 2, which has nothing)
	fs.add_file_borrow({}, combine_path("test", "short"), piece_size_check * 3);
	// piece 3 is owned exclusively by "next" and is fully present;
	// clearing "short"'s own range must never reach into it
	fs.add_file_borrow({}, combine_path("test", "next"), piece_size_check);
	fs.set_piece_length(piece_size_check);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	TEST_EQUAL(fs.num_pieces(), 4);

	error_code ec;
	create_directories(combine_path(save_path, "test"), ec);
	TEST_CHECK(!ec);

	std::vector<char> const truncated(std::size_t(piece_size_check + piece_size_check / 2), 'x');
	std::vector<char> const full_piece(std::size_t(piece_size_check), 'x');
	ofstream(fs.file_path(0_file, save_path).c_str())
		.write(truncated.data(), std::streamsize(truncated.size()));
	ofstream(fs.file_path(1_file, save_path).c_str())
		.write(full_piece.data(), std::streamsize(full_piece.size()));

	aux::vector<download_priority_t, file_index_t> priorities;
	aux::stat_cache stat;
	lt::renamed_files const rf;
	lt::filenames const fn(fs, rf);

	typed_bitfield<piece_index_t> const pieces =
		aux::check_pieces(fn, priorities, stat, save_path, partfile_true, no_partfile);

	TEST_CHECK(pieces.get_bit(0_piece)); // fully covered by the 1.5 pieces on disk
	TEST_CHECK(!pieces.get_bit(1_piece)); // only half covered
	TEST_CHECK(!pieces.get_bit(2_piece)); // not covered at all
	TEST_CHECK(pieces.get_bit(3_piece)); // belongs to "next", untouched by file 0

	delete_dirs(save_path);
}

TORRENT_TEST(check_pieces_directory)
{
	int const piece_size_check = 0x4000;
	std::string const save_path = absolute("temp_storage_check_pieces_directory");
	delete_dirs(save_path);

	file_storage fs;
	fs.add_file_borrow({}, combine_path("test", "only"), piece_size_check);
	fs.set_piece_length(piece_size_check);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	TEST_EQUAL(fs.num_pieces(), 1);

	error_code ec;
	create_directories(fs.file_path(0_file, save_path), ec);
	TEST_CHECK(!ec);

	aux::vector<download_priority_t, file_index_t> priorities;
	aux::stat_cache stat;
	lt::renamed_files const rf;
	lt::filenames const fn(fs, rf);

	typed_bitfield<piece_index_t> const pieces =
		aux::check_pieces(fn, priorities, stat, save_path, partfile_true, no_partfile);

	// a directory is reported as the is_a_directory error, not proof of
	// absence; it must not clear the piece
	TEST_CHECK(pieces.get_bit(0_piece));

	delete_dirs(save_path);
}

TORRENT_TEST(has_any_file_directory)
{
	std::string const save_path = absolute("temp_storage_has_any_file_directory");
	delete_dirs(save_path);

	file_storage fs;
	fs.add_file_borrow({}, combine_path("test", "only"), 1000);
	fs.set_piece_length(0x4000);
	fs.set_num_pieces(aux::calc_num_pieces(fs));

	error_code ec;
	create_directories(fs.file_path(0_file, save_path), ec);
	TEST_CHECK(!ec);

	aux::stat_cache stat;
	lt::renamed_files const rf;
	lt::filenames const fn(fs, rf);
	storage_error serr;

	// a directory is not evidence of real torrent data, same as a
	// missing file; only reachable here for a dont_download file,
	// whose data may live in a partfile instead
	TEST_CHECK(!aux::has_any_file(fn, save_path, combine_path(save_path, ".parts"), stat, serr));
	TEST_CHECK(!serr);

	delete_dirs(save_path);
}

namespace {

// each unit test runs in its own empty directory
std::string const has_any_file_save_path = ".";

file_storage make_fs_with_pads(std::vector<file_ent> const& files, int const piece_length)
{
	file_storage fs;
	int i = 0;
	for (auto const& e : files)
	{
		fs.add_file_borrow({},
			combine_path("t", "test" + std::to_string(i++)),
			e.size,
			e.pad ? file_storage::flag_pad_file : file_flags_t{});
	}
	fs.set_piece_length(piece_length);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	return fs;
}

void write_test_file(file_storage const& fs, file_index_t const file, int const size)
{
	std::string const path = fs.file_path(file, has_any_file_save_path);
	error_code ec;
	create_directories(parent_path(path), ec);
	TEST_CHECK(!ec);
	ofstream(path.c_str()).write(std::string(std::size_t(size), 'x').data(), size);
}

// windows reports most unusable paths as "not found", so a stat failure that
// isn't is injected through the cache instead
void make_unstatable(aux::stat_cache& cache, file_index_t const file)
{
	cache.set_error(file,
		error_code(boost::system::errc::permission_denied, boost::system::generic_category()));
}

std::string const has_any_file_part_file = combine_path(has_any_file_save_path, ".test.parts");

bool has_any_file(file_storage const& fs, aux::stat_cache& cache, storage_error& se)
{
	lt::renamed_files const rf;
	return aux::has_any_file(
		lt::filenames(fs, rf), has_any_file_save_path, has_any_file_part_file, cache, se);
}

bool has_any_file(file_storage const& fs, storage_error& se)
{
	aux::stat_cache cache;
	return has_any_file(fs, cache, se);
}

} // anonymous namespace

TORRENT_TEST(has_any_file_none)
{
	file_storage const fs = make_fs_with_pads({{0x4000, false}, {0x4000, false}}, 0x4000);
	storage_error se;
	TEST_CHECK(!has_any_file(fs, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_last)
{
	file_storage const fs =
		make_fs_with_pads({{0x4000, false}, {0x4000, false}, {0x4000, false}}, 0x4000);
	write_test_file(fs, 2_file, 1);
	storage_error se;
	TEST_CHECK(has_any_file(fs, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_empty_file)
{
	file_storage const fs = make_fs_with_pads({{0x4000, false}}, 0x4000);
	write_test_file(fs, 0_file, 0);
	storage_error se;
	TEST_CHECK(!has_any_file(fs, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_ignore_pad_file)
{
	file_storage const fs =
		make_fs_with_pads({{0x2000, false}, {0x2000, true}, {0x4000, false}}, 0x4000);
	// pad files are never stored on disk, so something at its path must not count
	write_test_file(fs, 1_file, 1);
	storage_error se;
	TEST_CHECK(!has_any_file(fs, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_pad_file_skipped)
{
	file_storage const fs =
		make_fs_with_pads({{0x2000, false}, {0x2000, true}, {0x4000, false}}, 0x4000);
	aux::stat_cache cache;
	make_unstatable(cache, 1_file);
	storage_error se;
	TEST_CHECK(!has_any_file(fs, cache, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_stat_error_then_file)
{
	file_storage const fs = make_fs_with_pads({{0x4000, false}, {0x4000, false}}, 0x4000);
	aux::stat_cache cache;
	make_unstatable(cache, 0_file);
	write_test_file(fs, 1_file, 1);
	storage_error se;
	TEST_CHECK(has_any_file(fs, cache, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_stat_error_reported)
{
	file_storage const fs = make_fs_with_pads(
		{{0x4000, false}, {0x4000, false}, {0x4000, false}, {0x4000, false}}, 0x4000);
	aux::stat_cache cache;
	make_unstatable(cache, 1_file);
	make_unstatable(cache, 3_file);
	storage_error se;
	TEST_CHECK(!has_any_file(fs, cache, se));
	TEST_CHECK(se);
	TEST_CHECK(se.ec != boost::system::errc::no_such_file_or_directory);
	TEST_EQUAL(se.file(), 1_file);
	TEST_CHECK(se.operation == operation_t::file_stat);
}

TORRENT_TEST(has_any_file_no_part_file)
{
	file_storage const fs = make_fs_with_pads({{0x4000, false}, {0x4000, false}}, 0x4000);
	storage_error se;
	TEST_CHECK(!has_any_file(fs, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_part_file_only)
{
	file_storage const fs = make_fs_with_pads({{0x4000, false}, {0x4000, false}}, 0x4000);
	ofstream(has_any_file_part_file.c_str()).write("x", 1);
	storage_error se;
	TEST_CHECK(has_any_file(fs, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_part_file_and_stat_error)
{
	file_storage const fs = make_fs_with_pads({{0x4000, false}, {0x4000, false}}, 0x4000);
	aux::stat_cache cache;
	make_unstatable(cache, 0_file);
	ofstream(has_any_file_part_file.c_str()).write("x", 1);
	// failing to stat a file must not hide the part file
	storage_error se;
	TEST_CHECK(has_any_file(fs, cache, se));
	TEST_CHECK(!se);
}

TORRENT_TEST(has_any_file_no_part_file_stat_error)
{
	file_storage const fs = make_fs_with_pads({{0x4000, false}, {0x4000, false}}, 0x4000);
	aux::stat_cache cache;
	make_unstatable(cache, 1_file);
	storage_error se;
	TEST_CHECK(!has_any_file(fs, cache, se));
	TEST_CHECK(se);
	TEST_EQUAL(se.file(), 1_file);
	TEST_CHECK(se.operation == operation_t::file_stat);
}

// the part file isn't stat'ed through the cache, so this needs a path stat
// really fails on, other than with "not found". Windows has none
#ifndef TORRENT_WINDOWS
TORRENT_TEST(has_any_file_part_file_stat_error)
{
	// longer than PATH_MAX
	std::string part_file = "t";
	for (int i = 0; i < 25; ++i)
		part_file = combine_path(part_file, std::string(200, 'x'));

	file_storage const fs = make_fs_with_pads({{0x4000, false}, {0x4000, false}}, 0x4000);
	aux::stat_cache cache;
	storage_error se;
	lt::renamed_files const rf;
	TEST_CHECK(
		!aux::has_any_file(lt::filenames(fs, rf), has_any_file_save_path, part_file, cache, se));
	TEST_CHECK(se);
	TEST_EQUAL(se.file(), torrent_status::error_file_partfile);
	TEST_CHECK(se.operation == operation_t::file_stat);
}
#endif

namespace {

bool got_file_rename_alert(alert const* a)
{
	return alert_cast<lt::file_renamed_alert>(a)
		|| alert_cast<lt::file_rename_failed_alert>(a);
}

} // anonymous namespace

TORRENT_TEST(rename_file)
{
	std::vector<char> buf;
	auto info = setup_torrent_info(buf);

	file_storage const& fs = info->layout();

	settings_pack pack = settings();
	pack.set_bool(settings_pack::disable_hash_checks, true);
	lt::session ses(pack);

	add_torrent_params p;
	p.ti = info;
	p.save_path = ".";
	error_code ec;
	torrent_handle h = ses.add_torrent(std::move(p), ec);

	// prevent race conditions of adding pieces while checking
	lt::torrent_status st = h.status();
	for (int i = 0; i < 40; ++i)
	{
		print_alerts(ses, "ses", true, true);
		st = h.status();
		if (st.state != torrent_status::checking_files
			&& st.state != torrent_status::checking_resume_data)
			break;
		std::this_thread::sleep_for(lt::milliseconds(100));
	}

	// make it a seed
	std::vector<char> tmp(std::size_t(info->piece_length()));
	for (auto const i : fs.piece_range())
		h.add_piece(i, &tmp[0]);

	// wait for the files to have been written

	for (int i = 0; i < info->num_pieces(); ++i)
	{
		alert const* pf = wait_for_alert(ses, piece_finished_alert::alert_type, "ses");
		TEST_CHECK(pf);
	}

	// now rename them. This is the test
	for (auto const i : fs.file_range())
	{
		std::string name = fs.file_path(i);
		h.rename_file(i, "temp_storage__" + name.substr(12));
	}

	// wait for the files to have been renamed
	for (int i = 0; i < info->num_files(); ++i)
	{
		alert const* fra = wait_for_alert(ses, file_renamed_alert::alert_type, "ses");
		TEST_CHECK(fra);
	}

	TEST_CHECK(exists(info->name() + "__"));

	// verify get_renamed_files() reflects all renames synchronously
	lt::renamed_files const rf = h.get_renamed_files();
	lt::filenames fn(fs, rf);
	for (auto const i : fs.file_range())
	{
		std::string name = fs.file_path(i);
		TEST_EQUAL(fn.file_path(i), "temp_storage__" + name.substr(12));
	}

	h.save_resume_data();
	alert const* ra = wait_for_alert(ses, save_resume_data_alert::alert_type);
	TEST_CHECK(ra);
	if (!ra) return;
	add_torrent_params resume = alert_cast<save_resume_data_alert>(ra)->params;

	auto const files = resume.renamed_files;
	for (auto const& i : files)
	{
		TEST_EQUAL(i.second.substr(0, 14), "temp_storage__");
	}
}

namespace {

void test_rename_file_fastresume(bool test_deprecated)
{
	std::string test_path = current_path();
	error_code ec;
	std::cout << "\n\n=== test rename file in fastresume ===" << std::endl;
	delete_dirs("tmp2");
	create_directory(combine_path(test_path, "tmp2"), ec);
	if (ec) std::cout << "create_directory: " << ec.message() << std::endl;
	ofstream file(combine_path(test_path, "tmp2/temporary").c_str());
	add_torrent_params atp = ::create_torrent(&file);
	file.close();
	TEST_CHECK(exists(combine_path(test_path, "tmp2/temporary")));

	add_torrent_params resume;
	{
		settings_pack pack = settings();
		lt::session ses(pack);

		add_torrent_params p;
		p.ti = atp.ti;
		p.save_path = combine_path(test_path, "tmp2");
		p.storage_mode = storage_mode_sparse;
		torrent_handle h = ses.add_torrent(std::move(p), ec);

		h.rename_file(0_file, "testing_renamed_files");
		std::cout << "renaming file" << std::endl;
		bool renamed = false;
		for (int i = 0; i < 30; ++i)
		{
			if (print_alerts(ses, "ses", true, true, &got_file_rename_alert)) renamed = true;
			torrent_status s = h.status();
			if (s.state == torrent_status::seeding && renamed) break;
			std::this_thread::sleep_for(lt::milliseconds(100));
		}
		std::cout << "stop loop" << std::endl;
		torrent_status s = h.status();
		TEST_CHECK(s.state == torrent_status::seeding);

		h.save_resume_data();
		alert const* ra = wait_for_alert(ses, save_resume_data_alert::alert_type);
		TEST_CHECK(ra);
		if (ra) resume = alert_cast<save_resume_data_alert>(ra)->params;
		ses.remove_torrent(h);
	}
	TEST_CHECK(!exists(combine_path(test_path, "tmp2/temporary")));
	TEST_CHECK(exists(combine_path(test_path, "tmp2/testing_renamed_files")));
	TEST_CHECK(!resume.renamed_files.empty());

	entry resume_ent = write_resume_data(resume);

	std::cout << resume_ent.to_string() << "\n";

	// make sure the fast resume check succeeds, even though we renamed the file
	{
		settings_pack pack = settings();
		lt::session ses(pack);

		add_torrent_params p;
		std::vector<char> const resume_data = bencode(resume_ent);
		TORRENT_UNUSED(test_deprecated);
#if TORRENT_ABI_VERSION == 1
		if (test_deprecated)
		{
			p.resume_data = resume_data;
		}
		else
#endif
		{
			p = read_resume_data(resume_data);
		}
		p.ti = atp.ti;
		p.save_path = combine_path(test_path, "tmp2");
		p.storage_mode = storage_mode_sparse;
		torrent_handle h = ses.add_torrent(std::move(p), ec);

		torrent_status stat;
		for (int i = 0; i < 50; ++i)
		{
			stat = h.status();
			print_alerts(ses, "ses");
			if (stat.state == torrent_status::seeding)
				break;
			std::this_thread::sleep_for(lt::milliseconds(100));
		}
		TEST_CHECK(stat.state == torrent_status::seeding);

		h.save_resume_data();
		alert const* ra = wait_for_alert(ses, save_resume_data_alert::alert_type);
		TEST_CHECK(ra);
		if (ra) resume = alert_cast<save_resume_data_alert>(ra)->params;
		ses.remove_torrent(h);
	}
	TEST_CHECK(!resume.renamed_files.empty());

	resume_ent = write_resume_data(resume);
	std::cout << resume_ent.to_string() << "\n";

	filesystem::remove_all(combine_path(test_path, "tmp2"));
}

} // anonymous namespace

TORRENT_TEST(rename_file_fastresume)
{
	test_rename_file_fastresume(false);
}

#if TORRENT_ABI_VERSION == 1
TORRENT_TEST(rename_file_fastresume_deprecated)
{
	test_rename_file_fastresume(true);
}
#endif

namespace {

void fill_pattern(span<char> buf)
{
	int counter = 0;
	for (char& v : buf)
	{
		v = char(counter & 0xff);
		++counter;
	}
}

void fill_pattern(span<span<char> const> bufs)
{
	int counter = 0;
	for (auto const& buf : bufs)
	{
		for (char& v : buf)
		{
			v = char(counter & 0xff);
			++counter;
		}
	}
}

bool check_pattern(std::vector<char> const& buf, int counter)
{
	unsigned char const* p = reinterpret_cast<unsigned char const*>(buf.data());
	for (int k = 0; k < int(buf.size()); ++k)
	{
		if (p[k] != (counter & 0xff)) return false;
		++counter;
	}
	return true;
}

template <typename Char>
void alloc_iov(span<Char>* iov, int num_bufs)
{
	for (std::size_t i = 0; i < static_cast<size_t>(num_bufs); ++i)
	{
		std::size_t const len = static_cast<std::size_t>(num_bufs) * (i + 1);
		iov[i] = { new char[len], static_cast<std::ptrdiff_t>(len) };
	}
}

// TODO: this should take a span
template <typename Char>
void free_iov(span<Char>* iov, int num_bufs)
{
	for (int i = 0; i < num_bufs; ++i)
	{
		delete[] iov[i].data();
		iov[i] = { nullptr, 0 };
	}
}

} // anonymous namespace

TORRENT_TEST(iovec_advance_bufs)
{
	span<char> iov1[10];
	span<char const> iov2[10];
	alloc_iov(iov1, 10);
	fill_pattern({iov1, 10});

	memcpy(iov2, iov1, sizeof(iov1));

	span<span<char const>> iov = iov2;

	// advance iov 13 bytes. Make sure what's left fits pattern 1 shifted
	// 13 bytes
	iov = aux::advance_bufs(iov, 13);

	// make sure what's in
	int counter = 13;
	for (auto buf : iov)
	{
		for (char v : buf)
		{
			TEST_EQUAL(v, static_cast<char>(counter));
			++counter;
		}
	}

	free_iov(iov1, 10);
}

TORRENT_TEST(iovec_copy_bufs)
{
	span<char> iov1[10];
	span<char> iov2[10];

	alloc_iov(iov1, 10);
	fill_pattern({iov1, 10});

	// copy exactly 106 bytes from iov1 to iov2
	int num_bufs = aux::copy_bufs(span<span<char> const>(iov1), 106, span<span<char>>(iov2));

	// verify that the first 100 bytes is pattern 1
	// and that the remaining bytes are pattern 2

	int counter = 0;
	for (int i = 0; i < num_bufs; ++i)
	{
		for (char v : iov2[i])
		{
			TEST_EQUAL(int(v), (counter & 0xff));
			++counter;
		}
	}
	TEST_EQUAL(counter, 106);

	free_iov(iov1, 10);
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(mmap_disk_io) { run_test<mmap_storage>(); }
#endif
TORRENT_TEST(posix_disk_io) { run_test<posix_storage>(); }
TORRENT_TEST(pread_disk_io) { run_test<pread_storage>(); }

namespace {

file_storage make_fs()
{
	file_storage fs;
	fs.add_file_borrow({}, combine_path("readwrite", "1"), 3);
	fs.add_file_borrow({}, combine_path("readwrite", "2"), 9);
	fs.add_file_borrow({}, combine_path("readwrite", "3"), 81);
	fs.add_file_borrow({}, combine_path("readwrite", "4"), 6561);
	fs.set_piece_length(0x1000);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	return fs;
}

struct test_fileop
{
	explicit test_fileop(int stripe_size) : m_stripe_size(stripe_size) {}

	int operator()(file_index_t const file_index, std::int64_t const file_offset
		, span<char> buf, storage_error&)
	{
		std::size_t offset = size_t(file_offset);
		if (file_index >= m_file_data.end_index())
		{
			m_file_data.resize(static_cast<int>(file_index) + 1);
		}

		std::size_t const write_size = std::size_t(std::min(m_stripe_size, int(buf.size())));
		buf = buf.first(int(write_size));

		std::vector<char>& file = m_file_data[file_index];

		if (offset + write_size > file.size())
			file.resize(offset + write_size);

		std::memcpy(&file[offset], buf.data(), write_size);
		return int(write_size);
	}

	int m_stripe_size;
	aux::vector<std::vector<char>, file_index_t> m_file_data;
};

struct test_read_fileop
{
	// EOF after size bytes read
	explicit test_read_fileop(int size) : m_size(size), m_counter(0) {}

	int operator()(file_index_t, std::int64_t /*file_offset*/
		, span<char> buf, storage_error&)
	{
		if (buf.size() > m_size)
			buf = buf.first(m_size);
		for (char& v : buf)
		{
			v = char(m_counter & 0xff);
			++m_counter;
		}
		m_size -= int(buf.size());
		return int(buf.size());
	}

	int m_size;
	int m_counter;
};

struct test_error_fileop
{
	// EOF after size bytes read
	explicit test_error_fileop(file_index_t error_file)
		: m_error_file(error_file) {}

	int operator()(file_index_t const file_index, std::int64_t /*file_offset*/
		, span<char> buf, storage_error& ec)
	{
		if (m_error_file == file_index)
		{
			ec.file(file_index);
			ec.ec.assign(boost::system::errc::permission_denied
				, boost::system::generic_category());
			ec.operation = operation_t::file_read;
			return 0;
		}
		return int(buf.size());
	}

	file_index_t m_error_file;
};

} // anonymous namespace

TORRENT_TEST(readwrite_stripe_1)
{
	file_storage fs = make_fs();
	test_fileop fop(1);
	storage_error ec;

	std::vector<char> buf(std::size_t(fs.total_size()));
	fill_pattern(buf);

	int ret = readwrite(fs, span<char>(buf), 0_piece, 0, ec, std::ref(fop));

	TEST_EQUAL(ret, fs.total_size());
	TEST_EQUAL(fop.m_file_data.size(), 4);
	TEST_EQUAL(fop.m_file_data[0_file].size(), 3);
	TEST_EQUAL(fop.m_file_data[1_file].size(), 9);
	TEST_EQUAL(fop.m_file_data[2_file].size(), 81);
	TEST_EQUAL(fop.m_file_data[3_file].size(), 6561);

	TEST_CHECK(check_pattern(fop.m_file_data[0_file], 0));
	TEST_CHECK(check_pattern(fop.m_file_data[1_file], 3));
	TEST_CHECK(check_pattern(fop.m_file_data[2_file], 3 + 9));
	TEST_CHECK(check_pattern(fop.m_file_data[3_file], 3 + 9 + 81));
}

TORRENT_TEST(readwrite_single_buffer)
{
	file_storage fs = make_fs();
	test_fileop fop(10000000);
	storage_error ec;

	std::vector<char> buf(size_t(fs.total_size()));
	fill_pattern(buf);

	int ret = readwrite(fs, span<char>(buf), 0_piece, 0, ec, std::ref(fop));

	TEST_EQUAL(ret, fs.total_size());
	TEST_EQUAL(fop.m_file_data.size(), 4);
	TEST_EQUAL(fop.m_file_data[0_file].size(), 3);
	TEST_EQUAL(fop.m_file_data[1_file].size(), 9);
	TEST_EQUAL(fop.m_file_data[2_file].size(), 81);
	TEST_EQUAL(fop.m_file_data[3_file].size(), 6561);

	TEST_CHECK(check_pattern(fop.m_file_data[0_file], 0));
	TEST_CHECK(check_pattern(fop.m_file_data[1_file], 3));
	TEST_CHECK(check_pattern(fop.m_file_data[2_file], 3 + 9));
	TEST_CHECK(check_pattern(fop.m_file_data[3_file], 3 + 9 + 81));
}

TORRENT_TEST(readwrite_read)
{
	file_storage fs = make_fs();
	test_read_fileop fop(10000000);
	storage_error ec;

	std::vector<char> buf(size_t(fs.total_size()));

	// read everything
	int ret = readwrite(fs, span<char>(buf), 0_piece, 0, ec, std::ref(fop));

	TEST_EQUAL(ret, fs.total_size());
	TEST_CHECK(check_pattern(buf, 0));
}

TORRENT_TEST(readwrite_read_short)
{
	file_storage fs = make_fs();
	test_read_fileop fop(100);
	storage_error ec;

	std::vector<char> buf(size_t(fs.total_size()));

	// read everything
	int ret = readwrite(fs, span<char>(buf), 0_piece, 0, ec, std::ref(fop));

	TEST_EQUAL(static_cast<int>(ec.file()), 3);

	TEST_EQUAL(ret, 100);
	buf.resize(100);
	TEST_CHECK(check_pattern(buf, 0));
}

TORRENT_TEST(readwrite_error)
{
	file_storage fs = make_fs();
	test_error_fileop fop(2_file);
	storage_error ec;

	std::vector<char> buf(size_t(fs.total_size()));

	// read everything
	int ret = readwrite(fs, span<char>(buf), 0_piece, 0, ec, std::ref(fop));

	TEST_EQUAL(ret, 12);
	TEST_EQUAL(static_cast<int>(ec.file()), 2);
	TEST_CHECK(ec.operation == operation_t::file_read);
	TEST_EQUAL(ec.ec, boost::system::errc::permission_denied);
	std::printf("error: %s\n", ec.ec.message().c_str());
}

TORRENT_TEST(readwrite_zero_size_files)
{
	file_storage fs;
	fs.add_file_borrow({}, combine_path("readwrite", "1"), 3);
	fs.add_file_borrow({}, combine_path("readwrite", "2"), 0);
	fs.add_file_borrow({}, combine_path("readwrite", "3"), 81);
	fs.add_file_borrow({}, combine_path("readwrite", "4"), 0);
	fs.add_file_borrow({}, combine_path("readwrite", "5"), 6561);
	fs.set_piece_length(0x1000);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	test_read_fileop fop(10000000);
	storage_error ec;

	std::vector<char> buf(size_t(fs.total_size()));

	// read everything
	int ret = readwrite(fs, span<char>(buf), 0_piece, 0, ec, std::ref(fop));

	TEST_EQUAL(ret, fs.total_size());
	TEST_CHECK(check_pattern(buf, 0));
}

TORRENT_TEST(move_storage_rolls_back_after_partfile_error)
{
	std::string const source = absolute("partfile_rollback_source");
	std::string const destination = absolute("partfile_rollback_destination");
	delete_dirs(source);
	delete_dirs(destination);

	file_storage fs;
	std::array<char const*, 2> const names = {{"first", "second"}};
	error_code ec;
	create_directories(combine_path(source, "payload"), ec);
	TEST_CHECK(!ec);
	for (char const* const name : names)
	{
		std::string const path = combine_path("payload", name);
		fs.add_file_borrow({}, path, 1);
		std::ofstream(combine_path(source, path).c_str()).put('x');
	}

	renamed_files const rf;
	storage_error se;
	bool partfile_move_attempted = false;
	status_t status;
	std::string save_path;
	std::tie(status, save_path) = aux::move_storage(
		filenames(fs, rf),
		source,
		destination,
		[&](std::string const&, error_code& error) {
			partfile_move_attempted = true;
			error = boost::system::errc::make_error_code(boost::system::errc::permission_denied);
		},
		move_flags_t::always_replace_files,
		se);

	TEST_CHECK(partfile_move_attempted);
	TEST_CHECK((status & disk_status::fatal_disk_error) != status_t{});
	TEST_EQUAL(save_path, source);
	TEST_CHECK(se.operation == operation_t::partfile_move);
	for (char const* const name : names)
	{
		std::string const path = combine_path("payload", name);
		TEST_CHECK(exists(combine_path(source, path)));
		TEST_CHECK(!exists(combine_path(destination, path)));
	}
}

TORRENT_TEST(move_storage_rollback_preserves_skipped_files)
{
	std::string const source = absolute("partfile_rollback_skip_source");
	std::string const destination = absolute("partfile_rollback_skip_destination");
	delete_dirs(source);
	delete_dirs(destination);

	error_code ec;
	create_directories(combine_path(source, "payload"), ec);
	TEST_CHECK(!ec);
	create_directories(combine_path(destination, "payload"), ec);
	TEST_CHECK(!ec);
	std::ofstream(combine_path(source, "payload/first").c_str()).put('s');
	std::ofstream(combine_path(source, "payload/second").c_str()).put('m');
	std::ofstream(combine_path(destination, "payload/first").c_str()).put('d');

	file_storage fs;
	fs.add_file_borrow({}, "payload/first", 1);
	fs.add_file_borrow({}, "payload/second", 1);
	renamed_files const rf;
	storage_error se;
	status_t status;
	std::string save_path;
	std::tie(status, save_path) = aux::move_storage(
		filenames(fs, rf),
		source,
		destination,
		[](std::string const&, error_code& error) {
			error = boost::system::errc::make_error_code(boost::system::errc::permission_denied);
		},
		move_flags_t::dont_replace,
		se);

	TEST_CHECK((status & disk_status::fatal_disk_error) != status_t{});
	TEST_EQUAL(save_path, source);
	TEST_EQUAL(std::ifstream(combine_path(source, "payload/first").c_str()).get(), 's');
	TEST_EQUAL(std::ifstream(combine_path(destination, "payload/first").c_str()).get(), 'd');
	TEST_EQUAL(std::ifstream(combine_path(source, "payload/second").c_str()).get(), 'm');
	TEST_CHECK(!exists(combine_path(destination, "payload/second")));
}

TORRENT_TEST(move_storage_rollback_preserves_missing_source_files)
{
	std::string const source = absolute("partfile_rollback_missing_source");
	std::string const destination = absolute("partfile_rollback_missing_destination");
	delete_dirs(source);
	delete_dirs(destination);

	error_code ec;
	create_directories(combine_path(source, "payload"), ec);
	TEST_CHECK(!ec);
	create_directories(combine_path(destination, "payload"), ec);
	TEST_CHECK(!ec);
	// "first" is declared in file_storage below but never created in source;
	// "destination/payload/first" is a pre-existing, unrelated file that a
	// rollback must not disturb.
	std::ofstream(combine_path(source, "payload/second").c_str()).put('m');
	std::ofstream(combine_path(destination, "payload/first").c_str()).put('d');

	file_storage fs;
	fs.add_file_borrow({}, "payload/first", 1);
	fs.add_file_borrow({}, "payload/second", 1);
	renamed_files const rf;
	storage_error se;
	status_t status;
	std::string save_path;
	std::tie(status, save_path) = aux::move_storage(
		filenames(fs, rf),
		source,
		destination,
		[](std::string const&, error_code& error) {
			error = boost::system::errc::make_error_code(boost::system::errc::permission_denied);
		},
		move_flags_t::always_replace_files,
		se);

	TEST_CHECK((status & disk_status::fatal_disk_error) != status_t{});
	TEST_EQUAL(save_path, source);
	TEST_CHECK(!exists(combine_path(source, "payload/first")));
	TEST_EQUAL(std::ifstream(combine_path(destination, "payload/first").c_str()).get(), 'd');
	TEST_EQUAL(std::ifstream(combine_path(source, "payload/second").c_str()).get(), 'm');
	TEST_CHECK(!exists(combine_path(destination, "payload/second")));
}

template <typename StorageType>
void test_move_storage_to_self(move_flags_t const flags, std::string const& suffix)
{
	// call move_storage with the path to the existing storage. should be a no-op
	std::string const save_path = current_path();
	std::string const test_path = absolute("temp_storage");
	delete_dirs(test_path);

	aux::session_settings set;
	std::vector<char> buf;
	typename file_pool_type<StorageType>::type fp;
	io_context ios;
	auto [s, info] = setup_torrent<StorageType>(fp, buf, save_path, set);

	span<char> const b = {&buf[0], 4};
	storage_error se;
	TEST_EQUAL(se.ec, boost::system::errc::success);
	write(s, set, b, 1_piece, 0, aux::open_mode::write, se);

	TEST_CHECK(exists(combine_path(test_path, combine_path("folder2", "test3.tmp"))));
	TEST_CHECK(exists(combine_path(test_path, combine_path("_folder3", "test4.tmp"))));
	TEST_EQUAL(se.ec, boost::system::errc::success);

	std::string const new_path = save_path + suffix;
	status_t const ret = s->move_storage(new_path, flags, se).first;
	TEST_EQUAL(se.ec, boost::system::errc::success);
	TEST_CHECK(ret == status_t{});
	if (se.ec)
	{
		std::cerr << "file: " << se.file() << '\n';
		std::cerr << "op: " << int(se.operation) << '\n';
		std::cerr << "ec: " << se.ec.message() << '\n';
	}

	TEST_CHECK(exists(test_path));

	TEST_CHECK(exists(combine_path(test_path, combine_path("folder2", "test3.tmp"))));
	TEST_CHECK(exists(combine_path(test_path, combine_path("_folder3", "test4.tmp"))));
}

template <typename StorageType>
void test_move_storage_to_self()
{
	for (auto const flags : {move_flags_t::always_replace_files,
			 move_flags_t::fail_if_exist,
			 move_flags_t::dont_replace})
	{
		test_move_storage_to_self<StorageType>(flags, "");
		test_move_storage_to_self<StorageType>(flags, "/");
#ifndef TORRENT_WINDOWS
		test_move_storage_to_self<StorageType>(flags, "/./");
		test_move_storage_to_self<StorageType>(flags, "/temp_storage/..");
#endif
#if TORRENT_HAS_SYMLINK && !defined TORRENT_WINDOWS
		error_code ec;
		remove("self_link", ec);
		storage_error se;
		aux::create_symlink(".", absolute("self_link"), se);
		TEST_CHECK(!se);
		test_move_storage_to_self<StorageType>(flags, "/self_link");
		remove("self_link", ec);
#endif
	}
}

template <typename StorageType>
void test_move_storage_into_self()
{
	std::string const save_path = current_path();
	delete_dirs("temp_storage");

	aux::session_settings set;
	std::vector<char> buf;
	typename file_pool_type<StorageType>::type fp;
	io_context ios;
	auto [s, info] = setup_torrent<StorageType>(fp, buf, save_path, set);

	span<char> const b = {&buf[0], 4};
	storage_error se;
	write(s, set, b, 2_piece, 0, aux::open_mode::write, se);

	std::string const test_path = combine_path(save_path, combine_path("temp_storage", "folder1"));
	s->move_storage(test_path, move_flags_t::always_replace_files, se);
	TEST_EQUAL(se.ec, boost::system::errc::success);

	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder1", "test2.tmp")))));

	// these directories and files are created up-front because they are empty files
	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder2", "test3.tmp")))));
	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("_folder3", "test4.tmp")))));
}

template <typename StorageType>
void test_move_storage_reset(move_flags_t const flags)
{
	std::string const save_path = current_path();
	std::string const test_path = absolute("temp_storage2");
	delete_dirs(test_path);

	aux::session_settings set;
	file_storage fs;
	std::vector<char> buf;
	typename file_pool_type<StorageType>::type fp;
	io_context ios;
	auto [s, ifno] = setup_torrent<StorageType>(fp, buf, save_path, set);

	span<char> const b = {&buf[0], 4};
	storage_error se;
	TEST_EQUAL(se.ec, boost::system::errc::success);
	write(s, set, b, 1_piece, 0, aux::open_mode::write, se);

	std::string const root = combine_path(save_path, "temp_storage");
	TEST_CHECK(exists(combine_path(root, combine_path("folder2", "test3.tmp"))));
	TEST_CHECK(exists(combine_path(root, combine_path("_folder3", "test4.tmp"))));
	std::string const root2 = combine_path(test_path, "temp_storage");
	TEST_CHECK(!exists(combine_path(root2, combine_path("folder2", "test3.tmp"))));
	TEST_CHECK(!exists(combine_path(root2, combine_path("_folder3", "test4.tmp"))));
	TEST_EQUAL(se.ec, boost::system::errc::success);

	std::string new_path;
	status_t ret;
	std::tie(ret, new_path) = s->move_storage(test_path, flags, se);
	TEST_EQUAL(new_path, test_path);
	TEST_EQUAL(se.ec, boost::system::errc::success);
	if (se.ec)
	{
		std::cerr << "file: " << se.file() << '\n';
		std::cerr << "op: " << int(se.operation) << '\n';
		std::cerr << "ec: " << se.ec.message() << '\n';
	}

	// the root directory is created, but none of the files are moved
	TEST_CHECK(exists(test_path));
	TEST_CHECK(!exists(combine_path(root2, combine_path("folder2", "test3.tmp"))));
	TEST_CHECK(!exists(combine_path(root2, combine_path("_folder3", "test4.tmp"))));
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(move_default_storage_to_self)
{
	test_move_storage_to_self<mmap_storage>();
}

TORRENT_TEST(move_default_storage_into_self)
{
	test_move_storage_into_self<mmap_storage>();
}

TORRENT_TEST(move_default_storage_reset)
{
	test_move_storage_reset<mmap_storage>(move_flags_t::reset_save_path);
	test_move_storage_reset<mmap_storage>(move_flags_t::reset_save_path_unchecked);
}
#endif

TORRENT_TEST(move_posix_storage_to_self)
{
	test_move_storage_to_self<posix_storage>();
}

TORRENT_TEST(move_posix_storage_into_self)
{
	test_move_storage_into_self<posix_storage>();
}

TORRENT_TEST(move_posix_storage_reset)
{
	test_move_storage_reset<posix_storage>(move_flags_t::reset_save_path);
	test_move_storage_reset<posix_storage>(move_flags_t::reset_save_path_unchecked);
}

TORRENT_TEST(move_pread_storage_to_self)
{
	test_move_storage_to_self<pread_storage>();
}

TORRENT_TEST(move_pread_storage_into_self)
{
	test_move_storage_into_self<pread_storage>();
}

TORRENT_TEST(move_pread_storage_reset)
{
	test_move_storage_reset<pread_storage>(move_flags_t::reset_save_path);
	test_move_storage_reset<pread_storage>(move_flags_t::reset_save_path_unchecked);
}

TORRENT_TEST(same_directory)
{
	std::string const root = absolute("same_directory");
	std::string const a = combine_path(root, "a");
	std::string const b = combine_path(root, "b");
	delete_dirs(root);
	error_code ec;
	create_directories(combine_path(a, "sub"), ec);
	TEST_CHECK(!ec);
	create_directories(b, ec);
	TEST_CHECK(!ec);

	TEST_CHECK(aux::same_directory(a, a));
	TEST_CHECK(aux::same_directory(a, a + "/"));
	TEST_CHECK(!aux::same_directory(a, b));
	TEST_CHECK(!aux::same_directory(a, combine_path(a, "sub")));

	// a path that doesn't exist only matches its own spelling
	std::string const missing = combine_path(root, "missing");
	TEST_CHECK(aux::same_directory(missing, missing));
	TEST_CHECK(!aux::same_directory(missing, missing + "/."));
	TEST_CHECK(!aux::same_directory(a, missing));
	TEST_CHECK(!aux::same_directory(missing, a));

#ifdef TORRENT_WINDOWS
	auto const upper = [](std::string p) {
		std::transform(p.begin(), p.end(), p.begin(), [](char const c) {
			return char(std::toupper(static_cast<unsigned char>(c)));
		});
		return p;
	};
	auto const forward_slashes = [](std::string p) {
		std::replace(p.begin(), p.end(), '\\', '/');
		return p;
	};
	TEST_CHECK(aux::same_directory(a, upper(a)));
	TEST_CHECK(aux::same_directory(upper(a), a));
	TEST_CHECK(!aux::same_directory(upper(a), b));
	TEST_CHECK(!aux::same_directory(a, upper(b)));
	TEST_CHECK(aux::same_directory(a, forward_slashes(a)));
	TEST_CHECK(aux::same_directory(forward_slashes(a), a));
	TEST_CHECK(aux::same_directory(a, a + "\\"));
	TEST_CHECK(aux::same_directory(a, forward_slashes(a) + "\\"));
	TEST_CHECK(aux::same_directory(upper(forward_slashes(a)) + "/", a));
	TEST_CHECK(!aux::same_directory(a, forward_slashes(combine_path(a, "sub"))));

	// a reserved DOS name is an ordinary directory under a "\\?\" path
	std::string const con = combine_path(root, "con");
	create_directories(con, ec);
	TEST_CHECK(!ec);
	TEST_CHECK(aux::same_directory(con, upper(con)));
	TEST_CHECK(!aux::same_directory(con, a));

	// it doesn't exist, so differing case isn't resolved
	TEST_CHECK(!aux::same_directory(missing, upper(missing)));
	TEST_CHECK(!aux::same_directory(missing, forward_slashes(missing)));
#else
	TEST_CHECK(aux::same_directory(a, a + "/."));
	TEST_CHECK(aux::same_directory(combine_path(combine_path(a, "sub"), ".."), a));
	TEST_CHECK(!aux::same_directory(combine_path(combine_path(a, "sub"), ".."), b));
#endif

#if TORRENT_HAS_SYMLINK
	storage_error se;
	aux::create_symlink("a", combine_path(root, "link_a"), se);
	TEST_CHECK(!se);
	TEST_CHECK(aux::same_directory(a, combine_path(root, "link_a")));
	TEST_CHECK(aux::same_directory(combine_path(root, "link_a"), a));
	TEST_CHECK(!aux::same_directory(b, combine_path(root, "link_a")));
	TEST_CHECK(aux::same_directory(
		combine_path(a, "sub"), combine_path(combine_path(root, "link_a"), "sub")));

	// a dangling link doesn't name any directory
	aux::create_symlink("missing", combine_path(root, "dangling"), se);
	TEST_CHECK(!se);
	TEST_CHECK(!aux::same_directory(missing, combine_path(root, "dangling")));
#endif
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(dont_move_intermingled_files)
{
	std::string const save_path = absolute("save_path_1");
	delete_dirs(combine_path(save_path, "temp_storage"));

	std::string const test_path = absolute("save_path_2");
	delete_dirs(combine_path(test_path, "temp_storage"));

	aux::session_settings set;
	std::vector<char> buf;
	typename file_pool_type<mmap_storage>::type fp;
	io_context ios;
	auto [s, info] = setup_torrent<mmap_storage>(fp, buf, save_path, set);

	span<char> b = {&buf[0], 4};
	storage_error se;
	s->write(set, b, 2_piece, 0, aux::open_mode::write, disk_job_flags_t{}, se);

	error_code ec;
	create_directory(combine_path(save_path, combine_path("temp_storage"
		, combine_path("_folder3", "alien_folder1"))), ec);
	TEST_EQUAL(ec, boost::system::errc::success);

	ofstream(combine_path(save_path, combine_path("temp_storage", "alien1.tmp")).c_str());
	ofstream(combine_path(save_path, combine_path("temp_storage", combine_path("folder1", "alien2.tmp"))).c_str());

	s->move_storage(test_path, move_flags_t::always_replace_files, se);
	TEST_EQUAL(se.ec, boost::system::errc::success);

	// torrent files moved to new place
	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder1", "test2.tmp")))));
	// these directories and files are created up-front because they are empty files
	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder2", "test3.tmp")))));
	TEST_CHECK(exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("_folder3", "test4.tmp")))));

	// intermingled files and directories are still in old place
	TEST_CHECK(exists(combine_path(save_path, combine_path("temp_storage"
		, "alien1.tmp"))));
	TEST_CHECK(!exists(combine_path(test_path, combine_path("temp_storage"
		, "alien1.tmp"))));
	TEST_CHECK(exists(combine_path(save_path, combine_path("temp_storage"
		, combine_path("folder1", "alien2.tmp")))));
	TEST_CHECK(!exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("folder1", "alien2.tmp")))));
	TEST_CHECK(exists(combine_path(save_path, combine_path("temp_storage"
		, combine_path("_folder3", "alien_folder1")))));
	TEST_CHECK(!exists(combine_path(test_path, combine_path("temp_storage"
		, combine_path("_folder3", "alien_folder1")))));
}
#endif

namespace {

void sync(lt::io_context& ioc, int& outstanding)
{
	while (outstanding > 0)
	{
		ioc.restart();
		ioc.run_one_for(lt::milliseconds(100));
	}
}

template <typename Fun>
void test_unaligned_read(lt::disk_io_constructor_type constructor, Fun fun)
{
	lt::io_context ioc;
	lt::counters cnt;
	lt::settings_pack pack;
	pack.set_int(lt::settings_pack::aio_threads, 1);
	pack.set_int(lt::settings_pack::file_pool_size, 2);

	std::unique_ptr<lt::disk_interface> disk_io
		= constructor(ioc, pack, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_io->abort(true); });

	lt::file_storage fs;
	fs.add_file_borrow({}, "test", lt::default_block_size * 2);
	fs.set_num_pieces(1);
	fs.set_piece_length(lt::default_block_size * 2);

	std::string const save_path = absolute("save_path");
	delete_dirs(combine_path(save_path, "test"));

	lt::aux::vector<lt::download_priority_t, lt::file_index_t> prios;
	lt::renamed_files rf;
	lt::storage_params params(fs
		, rf
		, save_path
		, {}
		, lt::storage_mode_sparse
		, prios
		, lt::sha1_hash("01234567890123456789")
		, true // v1-hashes
		, true // v2-hashes
		);

	lt::storage_holder t = disk_io->new_torrent(params, {});

	int outstanding = 0;
	lt::add_torrent_params atp;
	disk_io->async_check_files(t,
		&atp,
		lt::aux::vector<std::string, lt::file_index_t>{},
		[&](lt::status_t, lt::storage_error const&, lt::typed_bitfield<lt::piece_index_t>) {
			--outstanding;
		});
	++outstanding;
	disk_io->submit_jobs();
	sync(ioc, outstanding);

	fun(disk_io.get(), t, ioc, outstanding);

	t.reset();
}

struct write_handler
{
	write_handler(int& outstanding) : m_out(&outstanding) {}
	void operator()(lt::storage_error const& ec) const
	{
		--(*m_out);
		if (ec) std::cout << "async_write failed " << ec.ec.message() << '\n';
		TEST_CHECK(!ec);
	}
	int* m_out;
};

struct read_handler
{
	// disk_buffer_holder doesn't expose a size, so the caller is
	// responsible for sizing the read to default_block_size and
	// supplying that many expected bytes.
	read_handler(int& outstanding, char const* expected)
		: m_out(&outstanding)
		, m_exp(expected)
	{}
	void operator()(lt::disk_buffer_holder h, lt::storage_error const& ec) const
	{
		--(*m_out);
		if (ec) std::cout << "async_read failed " << ec.ec.message() << '\n';
		TEST_CHECK(!ec);
		TEST_CHECK(lt::span<char const>(m_exp, lt::default_block_size)
			== lt::span<char const>(h.data(), lt::default_block_size));
	}
	int* m_out;
	char const* m_exp;
};

void both_sides_from_store_buffer(lt::disk_interface* disk_io, lt::storage_holder const& t, lt::io_context& ioc, int& outstanding)
{
	std::vector<char> write_buffer(lt::default_block_size * 2);
	aux::random_bytes(write_buffer);

	lt::peer_request const req0{0_piece, 0, lt::default_block_size};
	lt::peer_request const req1{0_piece, lt::default_block_size, lt::default_block_size};

	// this is the unaligned read request
	lt::peer_request const req2{0_piece, lt::default_block_size / 2, lt::default_block_size};

	std::vector<char> const expected_buffer(write_buffer.begin() + req2.start
		, write_buffer.begin() + req2.start + req2.length);

	++outstanding;
	disk_io->async_write(t, req0, write_buffer.data(), {}, write_handler(outstanding));
	++outstanding;
	disk_io->async_write(t, req1, write_buffer.data() + lt::default_block_size, {}, write_handler(outstanding));
	++outstanding;
	disk_io->async_read(t, req2, read_handler(outstanding, expected_buffer.data()));
	disk_io->submit_jobs();
	sync(ioc, outstanding);
}

void first_side_from_store_buffer(lt::disk_interface* disk_io, lt::storage_holder const& t, lt::io_context& ioc, int& outstanding)
{
	std::vector<char> write_buffer(lt::default_block_size * 2);
	aux::random_bytes(write_buffer);

	lt::peer_request const req0{0_piece, 0, lt::default_block_size};
	lt::peer_request const req1{0_piece, lt::default_block_size, lt::default_block_size};

	// this is the unaligned read request
	lt::peer_request const req2{0_piece, lt::default_block_size / 2, lt::default_block_size};

	std::vector<char> const expected_buffer(write_buffer.begin() + req2.start
		, write_buffer.begin() + req2.start + req2.length);

	++outstanding;
	disk_io->async_write(t, req0, write_buffer.data(), {}, write_handler(outstanding));

	disk_io->submit_jobs();
	sync(ioc, outstanding);

	++outstanding;
	disk_io->async_write(t, req1, write_buffer.data() + lt::default_block_size, {}, write_handler(outstanding));
	++outstanding;
	disk_io->async_read(t, req2, read_handler(outstanding, expected_buffer.data()));
	disk_io->submit_jobs();
	sync(ioc, outstanding);
}

void second_side_from_store_buffer(lt::disk_interface* disk_io, lt::storage_holder const& t, lt::io_context& ioc, int& outstanding)
{
	std::vector<char> write_buffer(lt::default_block_size * 2);
	aux::random_bytes(write_buffer);

	lt::peer_request const req0{0_piece, 0, lt::default_block_size};
	lt::peer_request const req1{0_piece, lt::default_block_size, lt::default_block_size};

	// this is the unaligned read request
	lt::peer_request const req2{0_piece, lt::default_block_size / 2, lt::default_block_size};

	std::vector<char> const expected_buffer(write_buffer.begin() + req2.start
		, write_buffer.begin() + req2.start + req2.length);

	++outstanding;
	disk_io->async_write(t, req1, write_buffer.data() + lt::default_block_size, {}, write_handler(outstanding));
	disk_io->submit_jobs();
	sync(ioc, outstanding);

	++outstanding;
	disk_io->async_write(t, req0, write_buffer.data(), {}, write_handler(outstanding));
	++outstanding;
	disk_io->async_read(t, req2, read_handler(outstanding, expected_buffer.data()));
	disk_io->submit_jobs();
	sync(ioc, outstanding);
}

void none_from_store_buffer(lt::disk_interface* disk_io, lt::storage_holder const& t, lt::io_context& ioc, int& outstanding)
{
	std::vector<char> write_buffer(lt::default_block_size * 2);
	aux::random_bytes(write_buffer);

	lt::peer_request const req0{0_piece, 0, lt::default_block_size};
	lt::peer_request const req1{0_piece, lt::default_block_size, lt::default_block_size};

	// this is the unaligned read request
	lt::peer_request const req2{0_piece, lt::default_block_size / 2, lt::default_block_size};

	std::vector<char> const expected_buffer(write_buffer.begin() + req2.start
		, write_buffer.begin() + req2.start + req2.length);

	++outstanding;
	disk_io->async_write(t, req0, write_buffer.data(), {}, write_handler(outstanding));
	++outstanding;
	disk_io->async_write(t, req1, write_buffer.data() + lt::default_block_size, {}, write_handler(outstanding));
	disk_io->submit_jobs();
	sync(ioc, outstanding);

	++outstanding;
	disk_io->async_read(t, req2, read_handler(outstanding, expected_buffer.data()));
	disk_io->submit_jobs();
	sync(ioc, outstanding);
}

}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(mmap_unaligned_read_both_store_buffer)
{
	test_unaligned_read(lt::mmap_disk_io_constructor, both_sides_from_store_buffer);
	test_unaligned_read(lt::mmap_disk_io_constructor, first_side_from_store_buffer);
	test_unaligned_read(lt::mmap_disk_io_constructor, second_side_from_store_buffer);
	test_unaligned_read(lt::mmap_disk_io_constructor, none_from_store_buffer);
}
#endif

TORRENT_TEST(posix_unaligned_read_both_store_buffer)
{
	test_unaligned_read(lt::posix_disk_io_constructor, both_sides_from_store_buffer);
	test_unaligned_read(lt::posix_disk_io_constructor, first_side_from_store_buffer);
	test_unaligned_read(lt::posix_disk_io_constructor, second_side_from_store_buffer);
	test_unaligned_read(lt::posix_disk_io_constructor, none_from_store_buffer);
}

// new_piece_hint is a pure latency optimization (see
// disk_interface::new_piece_hint): a backend that acts on it (pread_disk_io,
// via a willneed job dispatched ahead of the queue) or ignores it (mmap,
// posix) must produce the same read result either way.
TORRENT_TEST_DISK_IO(new_piece_hint_does_not_disrupt_the_read)
{
	test_unaligned_read(disk_io,
		[](lt::disk_interface* d,
			lt::storage_holder const& t,
			lt::io_context& ioc,
			int& outstanding) {
			std::vector<char> write_buffer(default_block_size * 2);
			aux::random_bytes(write_buffer);

			peer_request const req0{0_piece, 0, default_block_size};
			peer_request const req1{0_piece, default_block_size, default_block_size};

			++outstanding;
			d->async_write(t, req0, write_buffer.data(), {}, write_handler(outstanding));
			++outstanding;
			d->async_write(
				t, req1, write_buffer.data() + default_block_size, {}, write_handler(outstanding));
			d->submit_jobs();
			sync(ioc, outstanding);

			// a fresh connection's first request for a piece, with an
			// established read-ahead window: exercises the flag end to end
			// without disrupting the read it rides along with. the hint names
			// the piece's second block, the only one past the request
			++outstanding;
			d->async_read(t,
				req0,
				read_handler(outstanding, write_buffer.data()),
				disk_interface::new_piece_hint,
				read_ahead_hint{1, 1});
			d->submit_jobs();
			sync(ioc, outstanding);
		});
}

TORRENT_TEST(iovec_bufs)
{
	span<char const> iov[10];

	for (int i = 1; i < 10; ++i)
	{
		alloc_iov(iov, i);

		int expected_size = 0;
		for (int k = 0; k < i; ++k) expected_size += i * (k + 1);
		TEST_EQUAL(aux::bufs_size(span<span<char const> const>(&iov[0], i)), expected_size);

		free_iov(iov, i);
	}
}

using part_file_flag_t = lt::flags::bitfield_flag<std::uint64_t, struct test_part_file_flag_type_tag>;

constexpr part_file_flag_t custom_path = 0_bit;

template <typename StorageType>
void test_part_file(lt::storage_mode_t const storage_mode, part_file_flag_t const flags)
{
	static int test_index = 0;

	std::cerr << "test_part_file " << test_index << " " << typeid(StorageType).name() << " storage_mode:" << storage_mode << " " << ((flags & custom_path ) ? " custom_path" : "") << std::endl;

	std::vector<char> piece0 = new_piece(17 + 612);

	delete_dirs("temp_storage");

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("temp_storage/test1.tmp", 17);
	fs.emplace_back("temp_storage/test2.tmp", 612);

	lt::create_torrent t(std::move(fs), piece_size, create_torrent::v1_only);
	TEST_CHECK(t.num_pieces() == 1);
	t.set_hash(0_piece, hasher(piece0).final());

	std::shared_ptr<torrent_info const> info = load_torrent_buffer(bencode(t.generate())).ti;

	aux::session_settings set;

	// avoid having two storages use the same files
	typename file_pool_type<StorageType>::type fp;
	boost::asio::io_context ios;
	aux::vector<download_priority_t, file_index_t> priorities = {1_pri, 0_pri};
	std::string const cwd = current_path();
	std::string download_dir = combine_path(cwd, "part_file_test_" + std::to_string(test_index));
	std::string const part_file_dir = combine_path(download_dir, "part_file_dir");
	++test_index;

	renamed_files rf;
	storage_params p(
		info->layout(),
		rf,
		download_dir,
		(flags & custom_path) ? "part_file_dir" : "",
		storage_mode,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()
	);
	auto s = make_storage<StorageType>(p, fp);

	storage_error ec;
	s->initialize(set, ec);
	TEST_CHECK(!ec);
	if (ec) print_error("initialize", 0, ec);

	int ret = 0;

	// write piece 1
	span<char> iov = span<char>(piece0);

	ret = write(s, set, iov, 0_piece, 0, aux::open_mode::write, ec);
	TEST_EQUAL(ret, int(iov.size()));
	if (ret != int(iov.size())) print_error("write", ret, ec);

	release_files(s, ec);

	// has_any_file should return true since we wrote data
	{
		storage_error haf_ec;
		TEST_CHECK(s->has_any_file(haf_ec));
		TEST_CHECK(!haf_ec);
	}

	// make sure the part file is stored in the expected location
	std::string const part_file_name = "." + aux::to_hex(p.info_hash) + ".parts";
	if (flags & custom_path)
	{
		TEST_CHECK(exists(combine_path(part_file_dir, part_file_name)));
		TEST_CHECK(!exists(combine_path(download_dir, part_file_name)));
	}
	else
	{
		TEST_CHECK(!exists(combine_path(part_file_dir, part_file_name)));
		TEST_CHECK(exists(combine_path(download_dir, part_file_name)));
	}

	// now move the torrent and make sure the part file is where it's expected to be
	std::string const new_download_dir = download_dir + "_new";
	std::string const new_part_file_dir = combine_path(new_download_dir, "part_file_dir");
	storage_error se;
	s->move_storage(new_download_dir, move_flags_t::always_replace_files, se);
	TEST_CHECK(!se);

	if (flags & custom_path)
	{
		TEST_CHECK(exists(combine_path(new_part_file_dir, part_file_name)));
		TEST_CHECK(!exists(combine_path(download_dir, part_file_name)));
		TEST_CHECK(!exists(combine_path(new_download_dir, part_file_name)));
	}
	else
	{
		TEST_CHECK(!exists(combine_path(new_part_file_dir, part_file_name)));
		TEST_CHECK(!exists(combine_path(download_dir, part_file_name)));
		TEST_CHECK(exists(combine_path(new_download_dir, part_file_name)));
	}

	// delete_files should remove the part file from the correct location
	s->delete_files(session::delete_files, se);
	if (se) print_error("delete_files", 0, se);
	TEST_CHECK(!se);

	if (flags & custom_path)
	{
		TEST_CHECK(!exists(combine_path(new_part_file_dir, part_file_name)));
	}
	else
	{
		TEST_CHECK(!exists(combine_path(new_download_dir, part_file_name)));
	}

	// has_any_file should return false after all files have been deleted
	{
		storage_error haf_ec;
		TEST_CHECK(!s->has_any_file(haf_ec));
		TEST_CHECK(!haf_ec);
	}
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(mmap_disk_io_part_file)
{
	for (auto storage_mode : { storage_mode_sparse, storage_mode_allocate })
	{
		for (auto flags : {part_file_flag_t{}, custom_path})
		{
			test_part_file<mmap_storage>(storage_mode, flags);
		}
	}
}
#endif

TORRENT_TEST(pread_disk_io_part_file)
{
	for (auto storage_mode : { storage_mode_sparse, storage_mode_allocate })
	{
		for (auto flags : {part_file_flag_t{}, custom_path})
		{
			test_part_file<pread_storage>(storage_mode, flags);
		}
	}
}

TORRENT_TEST(posix_disk_io_part_file)
{
	for (auto storage_mode : { storage_mode_sparse, storage_mode_allocate })
	{
		for (auto flags : {part_file_flag_t{}, custom_path})
		{
			test_part_file<posix_storage>(storage_mode, flags);
		}
	}
}

// Test the vec-write path (pread_storage::write(span<span<char const> const>))
// when a piece overlaps a 0-priority file. mmap_storage and posix_storage use
// the single-buffer readwrite() path so this overload is pread_storage-only.
//
// file_defs is a list of (block_count, priority) pairs. All files are packed
// into a single piece so that the write covers all of them at once.
static void test_write_vec_partfile(
	std::vector<std::pair<int, download_priority_t>> const& file_defs
	, lt::storage_mode_t const storage_mode)
{
	int const block = 0x4000; // 16 KiB

	int total_blocks = 0;
	for (auto const& [nblocks, _prio] : file_defs) total_blocks += nblocks;
	int const ps = block * total_blocks; // one piece covers all files

	std::vector<lt::create_file_entry> flist;
	aux::vector<download_priority_t, file_index_t> priorities;
	for (std::size_t i = 0; i < file_defs.size(); ++i)
	{
		auto const [nblocks, prio] = file_defs[i];
		flist.emplace_back("vec_test/f" + std::to_string(i) + ".tmp"
			, std::int64_t(block) * nblocks);
		priorities.push_back(prio);
	}

	lt::create_torrent t(std::move(flist), ps, lt::create_torrent::v1_only);
	TEST_CHECK(t.num_pieces() == 1);

	std::vector<std::vector<char>> blks(static_cast<std::size_t>(total_blocks));
	std::vector<char> full_piece;
	for (auto& b : blks)
	{
		b = new_piece(block);
		full_piece.insert(full_piece.end(), b.begin(), b.end());
	}
	t.set_hash(0_piece, hasher(full_piece).final());

	std::shared_ptr<torrent_info const> info = load_torrent_buffer(bencode(t.generate())).ti;

	aux::session_settings set;
	file_pool_type<pread_storage>::type fp;
	std::string const cwd = current_path();
	std::string const download_dir = combine_path(cwd, "pread_vec_partfile_test");
	delete_dirs(download_dir);
	renamed_files rf;
	storage_params p(
		info->layout(),
		rf,
		download_dir,
		{},
		storage_mode,
		priorities,
		sha1_hash{},
		info->v1(),
		info->v2()
	);
	auto s = make_storage<pread_storage>(p, fp);
	storage_error ec;
	s->initialize(set, ec);
	TEST_CHECK(!ec);
	if (ec) print_error("initialize", 0, ec);

	// write piece 0 as individual block-sized buffers via the vec overload.
	// any 0-priority file spanning more than one block causes bufs.size() > 1
	// in the part-file branch of the write lambda.
	std::vector<span<char const>> buf_spans;
	buf_spans.reserve(std::size_t(total_blocks));
	for (auto const& b : blks) buf_spans.emplace_back(b);
	span<span<char const> const> const vec_bufs(buf_spans.data()
		, static_cast<std::ptrdiff_t>(buf_spans.size()));
	int const wret = s->write(set, vec_bufs, 0_piece, 0
		, aux::open_mode::write, disk_job_flags_t{}, ec);
	TEST_EQUAL(wret, ps);
	TEST_CHECK(!ec);
	if (ec) print_error("write", wret, ec);

	std::vector<char> read_buf(static_cast<std::size_t>(ps));
	int const rret =
		s->read(set, read_buf, 0_piece, 0, aux::open_mode::read_only, disk_job_flags_t{}, {}, ec);
	TEST_EQUAL(rret, ps);
	TEST_CHECK(!ec);
	if (ec) print_error("read", rret, ec);
	TEST_CHECK(read_buf == full_piece);

	s->delete_files(session::delete_files, ec);
	if (ec) print_error("delete_files", 0, ec);
}

TORRENT_TEST(pread_write_vec_partfile_multi_buf)
{
	for (auto const sm : {storage_mode_sparse, storage_mode_allocate})
	{
		// 0-priority file (2 blocks) at the start of the piece
		test_write_vec_partfile({{2, 0_pri}, {2, 1_pri}}, sm);
		// 0-priority file (2 blocks) at the end of the piece
		test_write_vec_partfile({{2, 1_pri}, {2, 0_pri}}, sm);
		// 0-priority file (2 blocks) in the middle, normal files on both sides
		test_write_vec_partfile({{1, 1_pri}, {2, 0_pri}, {1, 1_pri}}, sm);
	}
}

// a hint starting at the end of the torrent has nothing to advise on.
// the predictor never produces one, but the function takes raw block
// indices and must not run off the end of the file list
TORRENT_TEST(read_ahead_range_end_of_torrent)
{
	using namespace lt;
	file_storage fs;
	int const ps = 0x8000;
	fs.add_file_borrow({}, "single", ps + 0x6000);
	fs.set_piece_length(ps);
	fs.set_num_pieces(aux::calc_num_pieces(fs));
	TEST_EQUAL(fs.num_pieces(), 2);

	aux::vector<download_priority_t, file_index_t> const prio;
	auto const no_part = [](file_index_t) { return false; };
	piece_index_t const last(1);

	// the last piece is 0x6000 bytes: one full block and one half block
	auto const at_end = aux::get_read_ahead_range(fs, prio, no_part, last, {2, 1});
	TEST_CHECK(!at_end.has_value());

	auto const mid = aux::get_read_ahead_range(fs, prio, no_part, last, {1, 1});
	TEST_CHECK(mid.has_value());
	if (mid)
	{
		TEST_EQUAL(mid->file_index, file_index_t(0));
		TEST_EQUAL(mid->offset, ps + 0x4000);
		TEST_EQUAL(mid->size, 0x2000);
	}
}

#if TORRENT_HAS_SYMLINK
namespace {

bool exists_no_follow(std::string const& p)
{
	file_status s;
	error_code ec;
	stat_file(p, &s, ec, dont_follow_links);
	return !ec;
}

}

TORRENT_TEST(target_traverses_symlink)
{
	std::string const root = absolute("traverses_symlink");
	delete_dirs(root);

	error_code ec;
	create_directories(combine_path(root, "real/sub"), ec);
	TEST_CHECK(!ec);
	create_directories(combine_path(root, "t/sub"), ec);
	TEST_CHECK(!ec);
	std::string const real = combine_path(root, "real");
	std::string const link_dir = combine_path(root, "link-dir");
	storage_error se;
	aux::create_symlink("t", link_dir, se);
	TEST_CHECK(!se);

	std::string const link = combine_path(link_dir, "link");
	std::string const sub_link = combine_path(link_dir, "sub/link");
	std::string const real_sub_link = combine_path(real, "sub/link");

	// only directories the target steps out of are checked
	TEST_CHECK(!aux::target_traverses_symlink("", link));
	TEST_CHECK(!aux::target_traverses_symlink("file", link));
	TEST_CHECK(!aux::target_traverses_symlink("sub/file", link));
	TEST_CHECK(!aux::target_traverses_symlink("../file", sub_link));

	// real directories
	TEST_CHECK(!aux::target_traverses_symlink("../file", real_sub_link));
	TEST_CHECK(!aux::target_traverses_symlink("../../file", real_sub_link));
	TEST_CHECK(!aux::target_traverses_symlink("../../real/file", real_sub_link));

	// stepping out of the symlink
	TEST_CHECK(aux::target_traverses_symlink("../file", link));
	TEST_CHECK(aux::target_traverses_symlink("../../file", sub_link));
	TEST_CHECK(aux::target_traverses_symlink("../t/file", link));

	// a directory that can't be inspected is assumed to be a symlink
	TEST_CHECK(aux::target_traverses_symlink("../file", combine_path(root, "missing/link")));
}

// the target of a symlink is relative to the lexical path of the link. If one
// of the directories the target steps out of (with "..") is a symlink on disk,
// the link would point somewhere else
TORRENT_TEST(create_symlink_through_symlink)
{
	std::string const root = absolute("symlink_through_symlink");
	delete_dirs(root);

	error_code ec;
	create_directories(combine_path(root, "t"), ec);
	TEST_CHECK(!ec);

	std::string const dir = combine_path(root, "a/b");
	storage_error se;
	aux::create_symlink("../../t", combine_path(dir, "link-dir"), se);
	TEST_CHECK(!se);

	// this would be created as "t/link"
	aux::create_symlink("../../../file", combine_path(dir, "link-dir/link"), se);
	TEST_CHECK(se.ec == boost::system::errc::too_many_symbolic_link_levels);
	TEST_CHECK(se.operation == operation_t::symlink);
	TEST_CHECK(!exists_no_follow(combine_path(root, "t/link")));

	// the same is true one directory further down
	se = storage_error();
	aux::create_symlink("../../../../file", combine_path(dir, "link-dir/sub/link"), se);
	TEST_CHECK(se.ec == boost::system::errc::too_many_symbolic_link_levels);
	TEST_CHECK(!exists_no_follow(combine_path(root, "t/sub/link")));

	// targets that don't step out of the symlinked directory are not affected
	se = storage_error();
	aux::create_symlink("file", combine_path(dir, "link-dir/link"), se);
	TEST_CHECK(!se);
	aux::create_symlink("../file", combine_path(dir, "link-dir/sub/link"), se);
	TEST_CHECK(!se);

	// and neither are links in actual directories
	aux::create_symlink("../../../file", combine_path(dir, "dir/link"), se);
	TEST_CHECK(!se);
}

// In the first torrent "a/b/L" is a symlink to a directory closer to the root.
// In the second torrent, with the same name, it's a directory containing a
// symlink. Both are valid on their own
template <typename StorageType>
void test_symlink_through_other_torrents_symlink()
{
	std::string const test_path = absolute("symlink_overlap");
	delete_dirs(test_path);

	file_storage fs1;
	fs1.set_piece_length(0x4000);
	fs1.add_file_borrow({}, "test/data", 0x4000);
	// an empty file is created up-front, along with its directory
	fs1.add_file_borrow({}, "test/t/empty", 0);
	fs1.add_file_borrow({}, "test/a/b/L", 0, file_storage::flag_symlink, 0, "t");
	fs1.set_num_pieces(1);

	file_storage fs2;
	fs2.set_piece_length(0x4000);
	fs2.add_file_borrow({}, "test/data", 0x4000);
	fs2.add_file_borrow({}, "test/a/b/L/link", 0, file_storage::flag_symlink, 0, "data");
	fs2.set_num_pieces(1);

	typename file_pool_type<StorageType>::type fp;
	aux::session_settings set;
	aux::vector<download_priority_t, file_index_t> priorities;
	renamed_files rf1;
	renamed_files rf2;

	storage_params p1{
		fs1, rf1, test_path, {}, storage_mode_sparse, priorities, sha1_hash{}, true, false};
	auto s1 = make_storage<StorageType>(p1, fp);
	storage_error se;
	s1->initialize(set, se);
	TEST_CHECK(!se);

	error_code ec;
	TEST_CHECK(is_directory(combine_path(test_path, "test/a/b/L"), ec));

	storage_params p2{
		fs2, rf2, test_path, {}, storage_mode_sparse, priorities, sha1_hash{}, true, false};
	auto s2 = make_storage<StorageType>(p2, fp);
	s2->initialize(set, se);
	TEST_CHECK(!se);

	// the link would have been created in "test/t", where its target resolves
	// to a different file
	TEST_CHECK(!exists_no_follow(combine_path(test_path, "test/t/link")));
	TEST_CHECK(!exists_no_follow(combine_path(test_path, "test/a/b/L/link")));
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(symlink_through_other_torrents_symlink_mmap)
{
	test_symlink_through_other_torrents_symlink<mmap_storage>();
}
#endif

TORRENT_TEST(symlink_through_other_torrents_symlink_posix)
{
	test_symlink_through_other_torrents_symlink<posix_storage>();
}

TORRENT_TEST(symlink_through_other_torrents_symlink_pread)
{
	test_symlink_through_other_torrents_symlink<pread_storage>();
}
#endif // TORRENT_HAS_SYMLINK

namespace {

std::string file_content(std::string const& p)
{
	std::vector<char> v;
	error_code ec;
	load_file(p, v, ec);
	TEST_CHECK(!ec);
	return {v.begin(), v.end()};
}

template <typename StorageType>
std::shared_ptr<StorageType> init_zero_prio_storage(file_storage const& fs,
	std::string const& test_path,
	typename file_pool_type<StorageType>::type& fp,
	aux::session_settings const& set)
{
	aux::vector<download_priority_t, file_index_t> priorities(
		std::size_t(fs.num_files()), dont_download);
	renamed_files rf;
	storage_params p{
		fs, rf, test_path, {}, storage_mode_sparse, priorities, sha1_hash{}, true, false};
	auto s = make_storage<StorageType>(p, fp);
	storage_error se;
	s->initialize(set, se);
	TEST_CHECK(!se);
	return s;
}

}

// zero-sized files are only created by initialize_storage() if they have
// non-zero priority. Raising the priority later creates them, but must never
// truncate anything already at the path
template <typename StorageType>
void test_empty_file_priority(bool const creates_once)
{
	std::string const test_path = absolute("empty_file_priority");
	delete_dirs(test_path);

	file_storage fs;
	fs.set_piece_length(0x4000);
	fs.add_file_borrow({}, "test/data", 0x4000);
	fs.add_file_borrow({}, "test/sub/empty", 0);
	fs.add_file_borrow({}, "test/existing", 0);
	fs.set_num_pieces(1);

	std::string const empty = combine_path(test_path, "test/sub/empty");
	std::string const existing = combine_path(test_path, "test/existing");
	error_code ec;
	create_directories(combine_path(test_path, "test"), ec);
	TEST_CHECK(!ec);
	ofstream(existing.c_str()) << "existing data";

	typename file_pool_type<StorageType>::type fp;
	aux::session_settings set;
	auto s = init_zero_prio_storage<StorageType>(fs, test_path, fp, set);
	TEST_CHECK(!exists(empty));

	aux::vector<download_priority_t, file_index_t> prio(
		std::size_t(fs.num_files()), default_priority);
	storage_error se;
	s->set_file_priority(set, prio, se);
	TEST_CHECK(!se);
	TEST_CHECK(exists(empty));
	TEST_EQUAL(file_content(empty), "");
	TEST_EQUAL(file_content(existing), "existing data");

	if (!creates_once)
		return;
	remove(empty, ec);
	TEST_CHECK(!ec);
	aux::vector<download_priority_t, file_index_t> no_download(
		std::size_t(fs.num_files()), dont_download);
	s->set_file_priority(set, no_download, se);
	TEST_CHECK(!se);
	s->set_file_priority(set, prio, se);
	TEST_CHECK(!se);
	TEST_CHECK(!exists(empty));
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(empty_file_priority_mmap) { test_empty_file_priority<mmap_storage>(true); }
#endif

TORRENT_TEST(empty_file_priority_posix) { test_empty_file_priority<posix_storage>(false); }

TORRENT_TEST(empty_file_priority_pread) { test_empty_file_priority<pread_storage>(true); }

template <typename StorageType>
void test_empty_file_attributes()
{
	std::string const test_path = absolute("empty_file_attributes");
	delete_dirs(test_path);

	file_storage fs;
	fs.set_piece_length(0x4000);
	fs.add_file_borrow({}, "test/data", 0x4000);
	fs.add_file_borrow({}, "test/exec", 0, file_storage::flag_executable);
	fs.add_file_borrow({}, "test/hidden", 0, file_storage::flag_hidden);
	fs.set_num_pieces(1);

	aux::vector<download_priority_t, file_index_t> priorities(
		std::size_t(fs.num_files()), default_priority);
	renamed_files rf;
	storage_params p{
		fs, rf, test_path, {}, storage_mode_sparse, priorities, sha1_hash{}, true, false};
	typename file_pool_type<StorageType>::type fp;
	auto s = make_storage<StorageType>(p, fp);
	aux::session_settings set;
	storage_error se;
	s->initialize(set, se);
	TEST_CHECK(!se);

	error_code ec;
	file_status st;
	stat_file(combine_path(test_path, "test/exec"), &st, ec);
	TEST_CHECK(!ec);
#ifndef TORRENT_WINDOWS
	TEST_CHECK(bool(st.mode & file_status::executable));
#endif

	stat_file(combine_path(test_path, "test/hidden"), &st, ec);
	TEST_CHECK(!ec);
#ifdef TORRENT_WINDOWS
	TEST_CHECK(bool(st.mode & file_status::hidden));
#endif
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(empty_file_attributes_mmap) { test_empty_file_attributes<mmap_storage>(); }
#endif

TORRENT_TEST(empty_file_attributes_posix) { test_empty_file_attributes<posix_storage>(); }

TORRENT_TEST(empty_file_attributes_pread) { test_empty_file_attributes<pread_storage>(); }

#if TORRENT_HAS_SYMLINK
// a session with symlink support may have left symlinks where a later session
// without it expects empty files. Neither the link nor its target may be
// touched
template <typename StorageType>
void test_empty_file_priority_over_symlink()
{
	std::string const test_path = absolute("empty_file_priority_symlink");
	delete_dirs(test_path);

	file_storage fs;
	fs.set_piece_length(0x4000);
	fs.add_file_borrow({}, "test/data", 0x4000);
	fs.add_file_borrow({}, "test/link", 0);
	fs.add_file_borrow({}, "test/dangling", 0);
	fs.add_file_borrow({}, "test/real_link", 0, file_storage::flag_symlink, 0, "target");
	fs.set_num_pieces(1);

	std::string const target = combine_path(test_path, "test/target");
	std::string const missing = combine_path(test_path, "test/missing");
	error_code ec;
	create_directories(combine_path(test_path, "test"), ec);
	TEST_CHECK(!ec);
	ofstream(target.c_str()) << "target data";
	storage_error se;
	aux::create_symlink("target", combine_path(test_path, "test/link"), se);
	TEST_CHECK(!se);
	aux::create_symlink("missing", combine_path(test_path, "test/dangling"), se);
	TEST_CHECK(!se);
	aux::create_symlink("target", combine_path(test_path, "test/real_link"), se);
	TEST_CHECK(!se);

	typename file_pool_type<StorageType>::type fp;
	aux::session_settings set;
	auto s = init_zero_prio_storage<StorageType>(fs, test_path, fp, set);

	aux::vector<download_priority_t, file_index_t> prio(
		std::size_t(fs.num_files()), default_priority);
	s->set_file_priority(set, prio, se);
	TEST_CHECK(!se);
	TEST_EQUAL(file_content(target), "target data");
	TEST_CHECK(!exists_no_follow(missing));
	file_status st;
	stat_file(combine_path(test_path, "test/link"), &st, ec, dont_follow_links);
	TEST_CHECK(!ec);
	TEST_CHECK(bool(st.mode & file_status::symlink));
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
TORRENT_TEST(empty_file_priority_over_symlink_mmap)
{
	test_empty_file_priority_over_symlink<mmap_storage>();
}
#endif

TORRENT_TEST(empty_file_priority_over_symlink_posix)
{
	test_empty_file_priority_over_symlink<posix_storage>();
}

TORRENT_TEST(empty_file_priority_over_symlink_pread)
{
	test_empty_file_priority_over_symlink<pread_storage>();
}

namespace {

void write_test_file(std::string const& p, char const* content)
{
	error_code ec;
	create_directories(parent_path(p), ec);
	TEST_CHECK(!ec);
	std::ofstream f(p.c_str());
	f << content;
}

// job must call the handler it is given, or this never returns
template <typename Job>
storage_error add_and_run(lt::disk_io_constructor_type disk_io,
	lt::add_torrent_params const& atp,
	std::string const& save_path,
	Job job)
{
	boost::asio::io_context ios;
	counters cnt;
	aux::session_settings sett;
	std::unique_ptr<disk_interface> io = disk_io(ios, sett, cnt);
	auto const abort_guard = lt::aux::scope_end([&] { io->abort(true); });
	lt::storage_holder st = add_symlink_torrent(*io, ios, atp, save_path);
	bool done = false;
	storage_error ret;
	job(*io, st, [&](storage_error const& e) {
		ret = e;
		done = true;
	});
	io->submit_jobs();
	ios.restart();
	run_until(ios, done);
	close_symlink_torrent(*io, st, ios);
	return ret;
}

void add_and_release(lt::disk_io_constructor_type disk_io,
	lt::add_torrent_params const& atp,
	std::string const& save_path)
{
	add_and_run(disk_io,
		atp,
		save_path,
		[](disk_interface&, lt::storage_holder const&, auto const& handler) {
			handler(storage_error{});
		});
}

storage_error add_and_move(lt::disk_io_constructor_type disk_io,
	lt::add_torrent_params const& atp,
	std::string const& save_path,
	std::string const& new_path)
{
	return add_and_run(disk_io,
		atp,
		save_path,
		[&](disk_interface& io, lt::storage_holder const& st, auto const& handler) {
			io.async_move_storage(st,
				new_path,
				move_flags_t::always_replace_files,
				[handler](status_t, std::string const&, storage_error const& e) { handler(e); });
		});
}

storage_error add_and_rename(lt::disk_io_constructor_type disk_io,
	lt::add_torrent_params const& atp,
	std::string const& save_path,
	std::string const& new_name)
{
	return add_and_run(disk_io,
		atp,
		save_path,
		[&](disk_interface& io, lt::storage_holder const& st, auto const& handler) {
			io.async_rename_file(st,
				1_file,
				new_name,
				[handler](
					std::string const&, file_index_t, storage_error const& e) { handler(e); });
		});
}

// a torrent rooted at "temp" moved from <save>/temp to <save> has its files
// under Rn/a1/a2/a3 resolved through this link
void plant_destination_link(lt::disk_io_constructor_type disk_io, std::string const& temp)
{
	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("Rn/q/e/L", 0x4000);
	fs.emplace_back("Rn/a1/a2/a3", 0, file_storage::flag_symlink, 0, "q");
	write_test_file(combine_path(temp, "Rn/q/e/L"), "KEEP");
	add_and_release(disk_io, load_symlink_torrent(std::move(fs)), temp);
}

} // anonymous namespace

// move_storage() of a symlink into a directory reached through a symlink must
// keep it pointing at the file the torrent declares
TORRENT_TEST_DISK_IO(move_storage_symlink_through_destination_link)
{
	std::string const base = absolute("symlink_move_dest");
	std::string const save = combine_path(base, "save");
	std::string const temp = combine_path(save, "temp");
	std::string const outside = combine_path(base, "outside");
	delete_dirs(base);
	write_test_file(combine_path(outside, "victim"), "ORIGINAL");
	plant_destination_link(disk_io, temp);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("temp/outside/decoy", 0x4000);
	fs.emplace_back("temp/Rn/a1/a2/a3/e/L", 0, file_storage::flag_symlink, 0, "outside");
	fs.emplace_back("temp/Rn/q/e/L/escaped", 0x4000);
	fs.emplace_back("temp/Rn/q/e/L/victim", 0x4000);
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	write_test_file(combine_path(temp, "temp/Rn/q/e/L/escaped"), "ESCAPED");
	write_test_file(combine_path(temp, "temp/Rn/q/e/L/victim"), "REPLACED");

	TEST_CHECK(add_and_move(disk_io, atp, temp, save));
	TEST_EQUAL(file_content(combine_path(outside, "victim")), "ORIGINAL");
	TEST_CHECK(!exists_no_follow(combine_path(outside, "escaped")));
	TEST_EQUAL(file_content(combine_path(temp, "Rn/q/e/L")), "KEEP");
}

// move_storage() must not move a symlink on disk that the torrent declares as
// a regular file
TORRENT_TEST_DISK_IO(move_storage_undeclared_symlink)
{
	std::string const base = absolute("symlink_move_undeclared");
	std::string const save = combine_path(base, "save");
	std::string const temp = combine_path(save, "temp");
	std::string const outside = combine_path(base, "outside");
	delete_dirs(base);
	write_test_file(combine_path(outside, "victim"), "ORIGINAL");
	plant_destination_link(disk_io, temp);

	std::vector<lt::create_file_entry> link_fs;
	link_fs.emplace_back("temp/outside/decoy", 0x4000);
	link_fs.emplace_back("temp/Rn/a1/a2/a3/e/L", 0, file_storage::flag_symlink, 0, "outside");
	add_and_release(disk_io, load_symlink_torrent(std::move(link_fs)), temp);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("temp/Rn/a1/a2/a3/e/L", 0);
	fs.emplace_back("temp/Rn/q/e/L/escaped", 0x4000);
	fs.emplace_back("temp/Rn/q/e/L/victim", 0x4000);
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	write_test_file(combine_path(temp, "temp/Rn/q/e/L/escaped"), "ESCAPED");
	write_test_file(combine_path(temp, "temp/Rn/q/e/L/victim"), "REPLACED");

	TEST_EQUAL(add_and_move(disk_io, atp, temp, save).ec, errors::mismatching_file_type);
	TEST_EQUAL(file_content(combine_path(outside, "victim")), "ORIGINAL");
	TEST_CHECK(!exists_no_follow(combine_path(outside, "escaped")));
}

// a declared symlink that was never created, because its directory is another
// torrent's link, must be skipped by move_storage(), not created at the
// destination
TORRENT_TEST_DISK_IO(move_storage_missing_declared_symlink)
{
	std::string const base = absolute("symlink_move_missing");
	std::string const save = combine_path(base, "save");
	std::string const dest = combine_path(base, "dest");
	delete_dirs(base);

	std::vector<lt::create_file_entry> link_fs;
	link_fs.emplace_back("test/x", 0x4000);
	link_fs.emplace_back("test/t/empty", 0);
	link_fs.emplace_back("test/a/b/L", 0, file_storage::flag_symlink, 0, "t");
	lt::add_torrent_params const link_atp = load_symlink_torrent(std::move(link_fs));
	add_and_release(disk_io, link_atp, save);
	add_and_release(disk_io, link_atp, dest);
	error_code ec;
	TEST_CHECK(is_directory(combine_path(dest, "test/a/b/L"), ec));

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("test/data", 0x4000);
	fs.emplace_back("test/a/b/L/link", 0, file_storage::flag_symlink, 0, "data");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	write_test_file(combine_path(save, "test/data"), "DATA");

	TEST_CHECK(!add_and_move(disk_io, atp, save, dest));
	TEST_EQUAL(file_content(combine_path(dest, "test/data")), "DATA");
	TEST_CHECK(!exists_no_follow(combine_path(dest, "test/t/link")));
}

TORRENT_TEST_DISK_IO(move_storage_symlink_replaces_file)
{
	std::string const base = absolute("symlink_move_replace_file");
	std::string const save = combine_path(base, "save");
	std::string const dest = combine_path(base, "dest");
	delete_dirs(base);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("T/data", 0x4000);
	fs.emplace_back("T/link", 0, file_storage::flag_symlink, 0, "data");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	write_test_file(combine_path(save, "T/data"), "DATA");
	write_test_file(combine_path(dest, "T/link"), "EXISTING");

	TEST_CHECK(!add_and_move(disk_io, atp, save, dest));
	std::string const link = combine_path(dest, "T/link");
	file_status s;
	error_code ec;
	stat_file(link, &s, ec, dont_follow_links);
	TEST_CHECK(!ec && bool(s.mode & file_status::symlink));
	TEST_EQUAL(file_content(link), "DATA");
}

TORRENT_TEST_DISK_IO(move_storage_symlink_does_not_replace_directory)
{
	std::string const base = absolute("symlink_move_replace_dir");
	std::string const save = combine_path(base, "save");
	std::string const dest = combine_path(base, "dest");
	delete_dirs(base);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("T/data", 0x4000);
	fs.emplace_back("T/link", 0, file_storage::flag_symlink, 0, "data");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	write_test_file(combine_path(save, "T/data"), "DATA");
	write_test_file(combine_path(dest, "T/link/inner"), "EXISTING");

	storage_error const se = add_and_move(disk_io, atp, save, dest);
	TEST_EQUAL(se.ec, boost::system::errc::file_exists);
	TEST_EQUAL(file_content(combine_path(dest, "T/link/inner")), "EXISTING");
	TEST_EQUAL(file_content(combine_path(save, "T/data")), "DATA");
}

// rename_file() of a symlink to a different depth must keep it pointing at
// the file the torrent declares
TORRENT_TEST_DISK_IO(rename_symlink_to_other_depth)
{
	std::string const base = absolute("symlink_rename_depth");
	std::string const save = combine_path(base, "save");
	delete_dirs(base);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("T/data", 0x4000);
	fs.emplace_back("T/a/b/link", 0, file_storage::flag_symlink, 0, "data");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	write_test_file(combine_path(save, "T/data"), "INSIDE");
	write_test_file(combine_path(base, "data"), "OUTSIDE");

	TEST_CHECK(!add_and_rename(disk_io, atp, save, combine_path("T", "link2")));
	std::string const new_link = combine_path(save, combine_path("T", "link2"));
	file_status s;
	error_code ec;
	stat_file(new_link, &s, ec, dont_follow_links);
	TEST_CHECK(!ec && bool(s.mode & file_status::symlink));
	TEST_EQUAL(file_content(new_link), "INSIDE");
}

// rename_file() must not rename a symlink on disk that the torrent declares as
// a regular file
TORRENT_TEST_DISK_IO(rename_undeclared_symlink)
{
	std::string const base = absolute("symlink_rename_undeclared");
	std::string const save = combine_path(base, "save");
	delete_dirs(base);

	std::vector<lt::create_file_entry> link_fs;
	link_fs.emplace_back("T/data", 0x4000);
	link_fs.emplace_back("T/a/b/link", 0, file_storage::flag_symlink, 0, "data");
	add_and_release(disk_io, load_symlink_torrent(std::move(link_fs)), save);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("T/dummy", 0x4000);
	fs.emplace_back("T/a/b/link", 0);
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));

	TEST_EQUAL(add_and_rename(disk_io, atp, save, combine_path("T", "link2")).ec,
		errors::mismatching_file_type);
	TEST_CHECK(!exists_no_follow(combine_path(save, combine_path("T", "link2"))));
}

// a declared symlink whose type can't be established must fail the move,
// not be recreated at the destination
TORRENT_TEST_DISK_IO(move_storage_declared_symlink_stat_error)
{
	std::string const base = absolute("symlink_move_stat_error");
	std::string const save = combine_path(base, "save");
	std::string const dest = combine_path(base, "dest");
	delete_dirs(base);

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("T/data", 0x4000);
	fs.emplace_back("T/f/link", 0, file_storage::flag_symlink, 0, "data");
	lt::add_torrent_params const atp = load_symlink_torrent(std::move(fs));
	write_test_file(combine_path(save, "T/data"), "DATA");
	// makes lstat() of T/f/link fail with ENOTDIR
	write_test_file(combine_path(save, "T/f"), "FILE");

	storage_error const ret = add_and_move(disk_io, atp, save, dest);
	TEST_EQUAL(ret.ec, boost::system::errc::not_a_directory);
	TEST_CHECK(ret.operation == operation_t::file_stat);
	TEST_CHECK(!exists_no_follow(combine_path(dest, "T/f/link")));
	TEST_EQUAL(file_content(combine_path(save, "T/data")), "DATA");
}
#endif // TORRENT_HAS_SYMLINK
