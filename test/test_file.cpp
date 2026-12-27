/*

Copyright (c) 2012-2022, Arvid Norberg
Copyright (c) 2016, 2018, 2020-2021, Alden Torres
Copyright (c) 2017, Andrei Kurushin
Copyright (c) 2017, Steven Siloti
Copyright (c) 2018, d-komarov
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/file.hpp"
#include "libtorrent/aux_/directory.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/numeric_cast.hpp"
#include "libtorrent/string_view.hpp"
#include "libtorrent/aux_/file_view_pool.hpp"
#include "libtorrent/aux_/numeric_cast.hpp"
#include "libtorrent/aux_/storage_utils.hpp"
#include "libtorrent/aux_/file_pool_impl.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "test.hpp"
#include "test_utils.hpp"
#include "setup_transfer.hpp"
#include <algorithm>
#include <cerrno>
#include <vector>
#include <set>
#include <thread>
#include <iostream>

#ifndef TORRENT_WINDOWS
#include <csignal>
#include <sys/resource.h>
#endif

using namespace lt;

namespace {

void touch_file(std::string const& filename, int size)
{
	std::vector<char> v;
	v.resize(aux::numeric_cast<std::size_t>(size));
	for (int i = 0; i < size; ++i)
		v[std::size_t(i)] = char(i & 255);

	ofstream(filename.c_str()).write(v.data(), lt::aux::numeric_cast<std::streamsize>(v.size()));
}

} // anonymous namespace

#ifndef TORRENT_WINDOWS
TORRENT_TEST(pwrite_all_short_write)
{
	struct rlimit original_limit;
	if (::getrlimit(RLIMIT_FSIZE, &original_limit) != 0)
	{
		TEST_ERROR("getrlimit failed");
		return;
	}

	constexpr rlim_t preferred_limit = 10'000;
	rlim_t const file_size_limit = original_limit.rlim_max == RLIM_INFINITY
		? preferred_limit
		: std::min(preferred_limit, original_limit.rlim_max);
	if (file_size_limit == 0)
	{
		TEST_ERROR("hard file-size limit is zero");
		return;
	}

	struct sigaction original_action;
	if (::sigaction(SIGXFSZ, nullptr, &original_action) != 0)
	{
		TEST_ERROR("could not read SIGXFSZ action");
		return;
	}

	if (::signal(SIGXFSZ, SIG_IGN) == SIG_ERR)
	{
		TEST_ERROR("could not ignore SIGXFSZ");
		return;
	}
	auto const restore_action = aux::scope_end([original_action] {
		if (::sigaction(SIGXFSZ, &original_action, nullptr) != 0)
			TEST_ERROR("could not restore SIGXFSZ action");
	});

	struct rlimit short_write_limit = original_limit;
	short_write_limit.rlim_cur = file_size_limit;
	if (::setrlimit(RLIMIT_FSIZE, &short_write_limit) != 0)
	{
		TEST_ERROR("could not set file-size limit");
		return;
	}
	auto const restore_limit = aux::scope_end([original_limit] {
		if (::setrlimit(RLIMIT_FSIZE, &original_limit) != 0)
			TEST_ERROR("could not restore file-size limit");
	});

	std::vector<char> buffer(std::size_t(file_size_limit) + 1024);
	aux::file_handle file(
		"pwrite-all-short-write", 0, aux::open_mode::write | aux::open_mode::truncate);
	error_code ec;
	int const written = aux::pwrite_all(file.fd(), buffer, 0, ec);

	TEST_EQUAL(written, int(file_size_limit));
	TEST_CHECK(ec == error_code(EFBIG, system_category()));
	TEST_EQUAL(file.get_size(), std::int64_t(file_size_limit));
}
#endif

TORRENT_TEST(create_directory)
{
	error_code ec;
	create_directory("__foobar__", ec);
	if (ec) std::printf("ERROR: create_directory: (%d) %s\n"
		, ec.value(), ec.message().c_str());
	TEST_CHECK(!ec);

	file_status st;
	stat_file("__foobar__", &st, ec);
	if (ec) std::printf("ERROR: stat_file: (%d) %s\n"
		, ec.value(), ec.message().c_str());
	TEST_CHECK(!ec);

	TEST_CHECK(st.mode & file_status::directory);

	remove("__foobar__", ec);
	if (ec) std::printf("ERROR: remove: (%d) %s\n"
		, ec.value(), ec.message().c_str());
	TEST_CHECK(!ec);
}

TORRENT_TEST(file_status)
{
	error_code ec;

	// test that the modification timestamps
	touch_file("__test_timestamp__", 10);

	file_status st1;
	stat_file("__test_timestamp__", &st1, ec);
	TEST_CHECK(!ec);

	// sleep for 3 seconds and then make sure the difference in timestamp is
	// between 2-4 seconds after touching it again
	std::this_thread::sleep_for(lt::milliseconds(3000));

	touch_file("__test_timestamp__", 10);

	file_status st2;
	stat_file("__test_timestamp__", &st2, ec);
	TEST_CHECK(!ec);

	int diff = int(st2.mtime - st1.mtime);
	std::printf("timestamp difference: %d seconds. expected approx. 3 seconds\n"
		, diff);

	TEST_CHECK(diff >= 2 && diff <= 4);
}

TORRENT_TEST(directory)
{
	error_code ec;

	create_directory("file_test_dir", ec);
	if (ec) std::printf("create_directory: %s\n", ec.message().c_str());
	TEST_CHECK(!ec);

	std::string cwd = current_working_directory();

	touch_file(combine_path("file_test_dir", "abc"), 10);
	touch_file(combine_path("file_test_dir", "def"), 100);
	touch_file(combine_path("file_test_dir", "ghi"), 1000);

	std::set<std::string> files;
	for (aux::directory i("file_test_dir", ec); !i.done(); i.next(ec))
	{
		std::string f = i.file();
		TEST_CHECK(files.count(f) == 0);
		files.insert(f);
		std::printf(" %s\n", f.c_str());
	}

	TEST_CHECK(files.count("abc") == 1);
	TEST_CHECK(files.count("def") == 1);
	TEST_CHECK(files.count("ghi") == 1);
	TEST_CHECK(files.count("..") == 1);
	TEST_CHECK(files.count(".") == 1);
	files.clear();

	remove_all("file_test_dir", ec);
	if (ec) std::printf("remove_all: %s\n", ec.message().c_str());
}

// test path functions
TORRENT_TEST(paths)
{
	TEST_EQUAL(combine_path("test1/", "test2"), "test1/test2");
	TEST_EQUAL(combine_path("test1", "."), "test1");
	TEST_EQUAL(combine_path(".", "test1"), "test1");
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(combine_path("test1\\", "test2"), "test1\\test2");
	TEST_EQUAL(combine_path("test1", "test2"), "test1\\test2");
#else
	TEST_EQUAL(combine_path("test1", "test2"), "test1/test2");
#endif

	// combine_path takes string_view arguments, so it must honor the
	// view's length and not read past it. Pass substring views that view
	// into the middle of longer null-terminated buffers to ensure the
	// extra trailing bytes are not picked up.
	{
		std::string const lhs_buf = "test1-extra";
		std::string const rhs_buf = "test2-extra";
		string_view const lhs = string_view(lhs_buf).substr(0, 5);
		string_view const rhs = string_view(rhs_buf).substr(0, 5);
#ifdef TORRENT_WINDOWS
		TEST_EQUAL(combine_path(lhs, rhs), "test1\\test2");
#else
		TEST_EQUAL(combine_path(lhs, rhs), "test1/test2");
#endif
	}

	TEST_EQUAL(extension("blah"), "");
	TEST_EQUAL(extension("blah.exe"), ".exe");
	TEST_EQUAL(extension("blah.foo.bar"), ".bar");
	TEST_EQUAL(extension("blah.foo."), ".");
	TEST_EQUAL(extension("blah.foo/bar"), "");

	TEST_EQUAL(remove_extension("blah"), "blah");
	TEST_EQUAL(remove_extension("blah.exe"), "blah");
	TEST_EQUAL(remove_extension("blah.foo.bar"), "blah.foo");
	TEST_EQUAL(remove_extension("blah.foo."), "blah.foo");

#ifdef TORRENT_WINDOWS
	TEST_EQUAL(is_root_path("c:\\blah"), false);
	TEST_EQUAL(is_root_path("c:\\"), true);
	TEST_EQUAL(is_root_path("\\\\"), true);
	TEST_EQUAL(is_root_path("\\\\foobar"), true);
	TEST_EQUAL(is_root_path("\\\\foobar\\"), true);
	TEST_EQUAL(is_root_path("\\\\foobar/"), true);
	TEST_EQUAL(is_root_path("\\\\foo/bar"), false);
	TEST_EQUAL(is_root_path("\\\\foo\\bar\\"), false);
#else
	TEST_EQUAL(is_root_path("/blah"), false);
	TEST_EQUAL(is_root_path("/"), true);
#endif

#ifdef TORRENT_WINDOWS
	TEST_CHECK(path_equal("c:\\blah\\", "c:\\blah"));
	TEST_CHECK(path_equal("c:\\blah", "c:\\blah"));
	TEST_CHECK(path_equal("c:\\blah/", "c:\\blah"));
	TEST_CHECK(path_equal("c:\\blah", "c:\\blah\\"));
	TEST_CHECK(path_equal("c:\\blah", "c:\\blah"));
	TEST_CHECK(path_equal("c:\\blah", "c:\\blah/"));

	TEST_CHECK(!path_equal("c:\\bla", "c:\\blah/"));
	TEST_CHECK(!path_equal("c:\\bla", "c:\\blah"));
	TEST_CHECK(!path_equal("c:\\blah", "c:\\bla"));
	TEST_CHECK(!path_equal("c:\\blah\\sdf", "c:\\blah"));
#else
	TEST_CHECK(path_equal("/blah", "/blah"));
	TEST_CHECK(path_equal("/blah/", "/blah"));
	TEST_CHECK(path_equal("/blah", "/blah"));
	TEST_CHECK(path_equal("/blah", "/blah/"));

	TEST_CHECK(!path_equal("/bla", "/blah/"));
	TEST_CHECK(!path_equal("/bla", "/blah"));
	TEST_CHECK(!path_equal("/blah", "/bla"));
	TEST_CHECK(!path_equal("/blah/sdf", "/blah"));
#endif

	// if has_parent_path() returns false
	// parent_path() should return the empty string
	TEST_EQUAL(parent_path("blah"), "");
	TEST_EQUAL(has_parent_path("blah"), false);
	TEST_EQUAL(parent_path("/blah/foo/bar"), "/blah/foo/");
	TEST_EQUAL(has_parent_path("/blah/foo/bar"), true);
	TEST_EQUAL(parent_path("/blah/foo/bar/"), "/blah/foo/");
	TEST_EQUAL(has_parent_path("/blah/foo/bar/"), true);
	TEST_EQUAL(parent_path("/a"), "/");
	TEST_EQUAL(has_parent_path("/a"), true);
	TEST_EQUAL(parent_path("/"), "");
	TEST_EQUAL(has_parent_path("/"), false);
	TEST_EQUAL(parent_path(""), "");
	TEST_EQUAL(has_parent_path(""), false);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(parent_path("\\\\"), "");
	TEST_EQUAL(has_parent_path("\\\\"), false);
	TEST_EQUAL(parent_path("c:\\"), "");
	TEST_EQUAL(has_parent_path("c:\\"), false);
	TEST_EQUAL(parent_path("c:\\a"), "c:\\");
	TEST_EQUAL(has_parent_path("c:\\a"), true);
	TEST_EQUAL(has_parent_path("\\\\a"), false);
	TEST_EQUAL(has_parent_path("\\\\foobar/"), false);
	TEST_EQUAL(has_parent_path("\\\\foobar\\"), false);
	TEST_EQUAL(has_parent_path("\\\\foo/bar\\"), true);
#endif

#ifdef TORRENT_WINDOWS
	TEST_EQUAL(is_complete("c:\\"), true);
	TEST_EQUAL(is_complete("c:\\foo\\bar"), true);
	TEST_EQUAL(is_complete("\\\\foo\\bar"), true);
	TEST_EQUAL(is_complete("foo/bar"), false);
	TEST_EQUAL(is_complete("\\\\"), true);
#else
	TEST_EQUAL(is_complete("/foo/bar"), true);
	TEST_EQUAL(is_complete("foo/bar"), false);
	TEST_EQUAL(is_complete("/"), true);
	TEST_EQUAL(is_complete(""), false);
#endif

	// is_complete must honor the string_view length and not read past it.
	// Pass substring views that view into the middle of longer buffers, so
	// that any read past the view's end would (with a sanitizer) flag UB
	// or (on Windows) potentially see ':' '\\' bytes and falsely report a
	// drive-letter-rooted path.
	{
		std::string const drive = "c:\\foo";
		std::string const rel = "foo/bar";
		// view just "c" out of "c:\\foo" — the ':' and '\\' are past the
		// view and must not be consulted.
		TEST_EQUAL(is_complete(string_view(drive).substr(0, 1)), false);
		// view "c:" out of "c:\\foo" — drive letter without separator.
		TEST_EQUAL(is_complete(string_view(drive).substr(0, 2)), false);
		// view "f" out of "foo/bar" — must not read past view to find '/'.
		TEST_EQUAL(is_complete(string_view(rel).substr(0, 1)), false);
	}

	TEST_EQUAL(complete("."), current_working_directory());

#ifdef TORRENT_WINDOWS
	TEST_EQUAL(complete(".\\foobar"), current_working_directory() + "\\foobar");
#else
	TEST_EQUAL(complete("./foobar"), current_working_directory() + "/foobar");
#endif
}

TORRENT_TEST(path_compare)
{
	TEST_EQUAL(path_compare("a/b/c", "x", "a/b/c", "x"), 0);

	// the path and filenames are implicitly concatenated when compared
	TEST_CHECK(path_compare("a/b/", "a", "a/b/c", "a") < 0);
	TEST_CHECK(path_compare("a/b/c", "a", "a/b/", "a") > 0);

	// if one path is shorter and a substring of the other, they are considered
	// equal. This case is invalid for the purposes of sorting files in v2
	// torrents and will fail anyway
	TEST_EQUAL(path_compare("a/b/", "c", "a/b/c", "a"), 0);
	TEST_EQUAL(path_compare("a/b/c", "a", "a/b", "c"), 0);

	TEST_CHECK(path_compare("foo/b/c", "x", "a/b/c", "x") > 0);
	TEST_CHECK(path_compare("a/b/c", "x", "foo/b/c", "x") < 0);
	TEST_CHECK(path_compare("aaa/b/c", "x", "a/b/c", "x") > 0);
	TEST_CHECK(path_compare("a/b/c", "x", "aaa/b/c", "x") < 0);
	TEST_CHECK(path_compare("a/b/c/2", "x", "a/b/c/1", "x") > 0);
	TEST_CHECK(path_compare("a/b/c/1", "x", "a/b/c/2", "x") < 0);
	TEST_CHECK(path_compare("a/1/c", "x", "a/2/c", "x") < 0);
	TEST_CHECK(path_compare("a/a/c", "x", "a/aa/c", "x") < 0);
	TEST_CHECK(path_compare("a/aa/c", "x", "a/a/c", "x") > 0);
}

TORRENT_TEST(filename)
{
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(filename("blah"), "blah");
	TEST_EQUAL(filename("\\blah\\foo\\bar"), "bar");
	TEST_EQUAL(filename("\\blah\\foo\\bar\\"), "bar");
	TEST_EQUAL(filename("blah\\"), "blah");
#endif
	TEST_EQUAL(filename("blah"), "blah");
	TEST_EQUAL(filename("/blah/foo/bar"), "bar");
	TEST_EQUAL(filename("/blah/foo/bar/"), "bar");
	TEST_EQUAL(filename("blah/"), "blah");
}

TORRENT_TEST(split_path)
{
	using r = std::pair<string_view, string_view>;

#ifdef TORRENT_WINDOWS
	TEST_CHECK(lsplit_path("\\b\\c\\d") == r("b", "c\\d"));
	TEST_CHECK(lsplit_path("a\\b\\c\\d") == r("a", "b\\c\\d"));
	TEST_CHECK(lsplit_path("a") == r("a", ""));
	TEST_CHECK(lsplit_path("") == r("", ""));

	TEST_CHECK(lsplit_path("a\\b/c\\d") == r("a", "b/c\\d"));
	TEST_CHECK(lsplit_path("a/b\\c\\d") == r("a", "b\\c\\d"));

	TEST_CHECK(rsplit_path("a\\b\\c\\d\\") == r("a\\b\\c", "d"));
	TEST_CHECK(rsplit_path("\\a\\b\\c\\d") == r("\\a\\b\\c", "d"));
	TEST_CHECK(rsplit_path("\\a") == r("", "a"));
	TEST_CHECK(rsplit_path("a") == r("", "a"));
	TEST_CHECK(rsplit_path("") == r("", ""));

	TEST_CHECK(rsplit_path("a\\b/c\\d\\") == r("a\\b/c", "d"));
	TEST_CHECK(rsplit_path("a\\b\\c/d\\") == r("a\\b\\c", "d"));
#endif
	TEST_CHECK(lsplit_path("/b/c/d") == r("b", "c/d"));
	TEST_CHECK(lsplit_path("a/b/c/d") == r("a", "b/c/d"));
	TEST_CHECK(lsplit_path("a") == r("a", ""));
	TEST_CHECK(lsplit_path("") == r("", ""));

	TEST_CHECK(rsplit_path("a/b/c/d/") == r("a/b/c", "d"));
	TEST_CHECK(rsplit_path("/a/b/c/d") == r("/a/b/c", "d"));
	TEST_CHECK(rsplit_path("/a") == r("", "a"));
	TEST_CHECK(rsplit_path("a") == r("", "a"));
	TEST_CHECK(rsplit_path("") == r("", ""));
}

TORRENT_TEST(split_path_pos)
{
	using r = std::pair<string_view, string_view>;

#ifdef TORRENT_WINDOWS
	TEST_CHECK(lsplit_path("\\b\\c\\d", 0) == r("b", "c\\d"));
	TEST_CHECK(lsplit_path("\\b\\c\\d", 1) == r("b", "c\\d"));
	TEST_CHECK(lsplit_path("\\b\\c\\d", 2) == r("b", "c\\d"));
	TEST_CHECK(lsplit_path("\\b\\c\\d", 3) == r("b\\c", "d"));
	TEST_CHECK(lsplit_path("\\b\\c\\d", 4) == r("b\\c", "d"));
	TEST_CHECK(lsplit_path("\\b\\c\\d", 5) == r("b\\c\\d", ""));
	TEST_CHECK(lsplit_path("\\b\\c\\d", 6) == r("b\\c\\d", ""));

	TEST_CHECK(lsplit_path("b\\c\\d", 0) == r("b", "c\\d"));
	TEST_CHECK(lsplit_path("b\\c\\d", 1) == r("b", "c\\d"));
	TEST_CHECK(lsplit_path("b\\c\\d", 2) == r("b\\c", "d"));
	TEST_CHECK(lsplit_path("b\\c\\d", 3) == r("b\\c", "d"));
	TEST_CHECK(lsplit_path("b\\c\\d", 4) == r("b\\c\\d", ""));
	TEST_CHECK(lsplit_path("b\\c\\d", 5) == r("b\\c\\d", ""));
#endif
	TEST_CHECK(lsplit_path("/b/c/d", 0) == r("b", "c/d"));
	TEST_CHECK(lsplit_path("/b/c/d", 1) == r("b", "c/d"));
	TEST_CHECK(lsplit_path("/b/c/d", 2) == r("b", "c/d"));
	TEST_CHECK(lsplit_path("/b/c/d", 3) == r("b/c", "d"));
	TEST_CHECK(lsplit_path("/b/c/d", 4) == r("b/c", "d"));
	TEST_CHECK(lsplit_path("/b/c/d", 5) == r("b/c/d", ""));
	TEST_CHECK(lsplit_path("/b/c/d", 6) == r("b/c/d", ""));

	TEST_CHECK(lsplit_path("b/c/d", 0) == r("b", "c/d"));
	TEST_CHECK(lsplit_path("b/c/d", 1) == r("b", "c/d"));
	TEST_CHECK(lsplit_path("b/c/d", 2) == r("b/c", "d"));
	TEST_CHECK(lsplit_path("b/c/d", 3) == r("b/c", "d"));
	TEST_CHECK(lsplit_path("b/c/d", 4) == r("b/c/d", ""));
	TEST_CHECK(lsplit_path("b/c/d", 5) == r("b/c/d", ""));
}

TORRENT_TEST(hard_link)
{
	// try to create a hard link to see what happens
	// first create a regular file to then add another link to.

	// create a file, write some stuff to it, create a hard link to that file,
	// read that file and assert we get the same stuff we wrote to the first file
	lt::span<char const> str = "abcdefghijklmnopqrstuvwxyz";
	ofstream("original_file").write(str.data(), str.size());

	error_code ec;
	hard_link("original_file", "second_link", ec);

	if (ec)
		std::printf("hard_link failed: [%s] %s\n", ec.category().name(), ec.message().c_str());
	TEST_EQUAL(ec, error_code());


	char test_buf[27] = {};
	std::ifstream("second_link").read(test_buf, 27);
	TEST_CHECK(test_buf == "abcdefghijklmnopqrstuvwxyz"_sv);

	remove("original_file", ec);
	if (ec)
		std::printf("remove failed: [%s] %s\n", ec.category().name(), ec.message().c_str());

	remove("second_link", ec);
	if (ec)
		std::printf("remove failed: [%s] %s\n", ec.category().name(), ec.message().c_str());
}

TORRENT_TEST(stat_file)
{
	file_status st;
	error_code ec;
	stat_file("no_such_file_or_directory.file", &st, ec);
	TEST_CHECK(ec);
	TEST_EQUAL(ec, boost::system::errc::no_such_file_or_directory);
}

TORRENT_TEST(relative_path)
{
#ifdef TORRENT_WINDOWS
#define S "\\"
#else
#define S "/"
#endif
	TEST_EQUAL(lexically_relative("A" S "B" S "C", "A" S "C" S "B")
		, ".." S ".." S "C" S "B");

	TEST_EQUAL(lexically_relative("A" S "B" S "C" S, "A" S "C" S "B")
		, ".." S ".." S "C" S "B");

	TEST_EQUAL(lexically_relative("A" S "B" S "C" S, "A" S "C" S "B" S)
		, ".." S ".." S "C" S "B");

	TEST_EQUAL(lexically_relative("A" S "B" S "C", "A" S "B" S "B")
		, ".." S "B");

	TEST_EQUAL(lexically_relative("A" S "B" S "C", "A" S "B" S "C")
		, "");

	TEST_EQUAL(lexically_relative("A" S "B", "A" S "B")
		, "");

	TEST_EQUAL(lexically_relative("A" S "B", "A" S "B" S "C")
		, "C");

	TEST_EQUAL(lexically_relative("A" S, "A" S)
		, "");

	TEST_EQUAL(lexically_relative("", "A" S "B" S "C")
		, "A" S "B" S "C");

	TEST_EQUAL(lexically_relative("A" S "B" S "C", "")
		, ".." S ".." S ".." S);

	TEST_EQUAL(lexically_relative("", ""), "");
}

TORRENT_TEST(lexically_relative_normal)
{
#ifdef TORRENT_WINDOWS
#define S "\\"
#else
#define S "/"
#endif

	auto rel = [](string_view base, string_view target) {
		error_code ec;
		auto const out = lexically_relative_normal(base, target, ec);
		TEST_CHECK(!ec);
		return out;
	};

	auto rel_fail = [](string_view base, string_view target) {
		error_code ec;
		auto const out = lexically_relative_normal(base, target, ec);
		TEST_CHECK(ec);
		TEST_EQUAL(out, "");
	};

	// target equals base
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b"), "");

	// target inside base, no special components
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c"), "c");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S "d"), "c" S "d");
	TEST_EQUAL(rel(S "a", S "a" S "b" S "c" S "d"), "b" S "c" S "d");

	// "." in target is skipped
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "." S "c"), "c");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S "."), "c");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "." S "." S "c"), "c");

	// ".." in target resolves against the preceding component (within
	// the part of target after the common prefix)
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S ".."), "");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S ".." S "d"), "d");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S "d" S ".."), "c");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S "d" S ".." S ".."), "");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S "d" S ".." S ".." S "e"), "e");

	// trailing separator on either side
	TEST_EQUAL(rel(S "a" S "b" S, S "a" S "b" S "c"), "c");
	TEST_EQUAL(rel(S "a" S "b", S "a" S "b" S "c" S), "c");

	// base has no components (just root) — strip loop never runs
	TEST_EQUAL(rel(S, S), "");
	TEST_EQUAL(rel(S, S "a"), "a");
	TEST_EQUAL(rel(S, S "a" S "b"), "a" S "b");
	TEST_EQUAL(rel(S, S "a" S "." S "b"), "a" S "b");
	TEST_EQUAL(rel(S, S "a" S ".." S "b"), "b");
	rel_fail(S, S "..");

	// target sibling of base
	rel_fail(S "a" S "b", S "a" S "c");
	rel_fail(S "a" S "b" S "x", S "a" S "b" S "y");

	// target above base
	rel_fail(S "a" S "b", S "a");
	rel_fail(S "a" S "b" S "c", S "a");
	rel_fail(S "a" S "b", S);

	// target on a different absolute root
	rel_fail(S "a" S "b", S "x" S "y");

	// ".." in target underflows the in-target stack (would step above
	// the common prefix)
	rel_fail(S "a" S "b", S "a" S "b" S "..");
	rel_fail(S "a" S "b", S "a" S "b" S "c" S ".." S ".." S "..");
	rel_fail(S "a" S "b", S "a" S "b" S "c" S ".." S "..");
#undef S
}

// UNC tests
#if TORRENT_USE_UNC_PATHS

namespace {
std::tuple<int, bool> current_directory_caps()
{
#ifdef TORRENT_WINDOWS
	DWORD maximum_component_length = FILENAME_MAX;
	DWORD file_system_flags = 0;
	if (GetVolumeInformation(nullptr
		, nullptr, 0, nullptr
		, &maximum_component_length, &file_system_flags, nullptr, 0) == 0)
	{
		error_code ec(GetLastError(), system_category());
		std::printf("GetVolumeInformation: [%s : %d] %s\n"
			, ec.category().name(), ec.value(), ec.message().c_str());
		// ignore errors, this is best-effort
	}
	bool const support_hard_links = ((file_system_flags & FILE_SUPPORTS_HARD_LINKS) != 0);
	return std::make_tuple(int(maximum_component_length), support_hard_links);
#else
	return std::make_tuple(255, true);
#endif
}
} // anonymous namespace

TORRENT_TEST(unc_tests)
{
	using lt::canonicalize_path;
	TEST_EQUAL(canonicalize_path("c:\\a\\..\\b"), "c:\\b");
	TEST_EQUAL(canonicalize_path("a\\..\\b"), "b");
	TEST_EQUAL(canonicalize_path("a\\..\\.\\b"), "b");
	TEST_EQUAL(canonicalize_path("\\.\\a"), "\\a");
	TEST_EQUAL(canonicalize_path("\\\\bla\\.\\a"), "\\\\bla\\a");
	TEST_EQUAL(canonicalize_path("c:\\bla\\a"), "c:\\bla\\a");

	error_code ec;

	std::vector<std::string> special_names
	{
		"CON", "PRN", "AUX", "NUL",
		"COM1", "COM2", "COM3", "COM4",
		"COM5", "COM6", "COM7", "COM8",
		"COM9", "LPT1", "LPT2", "LPT3",
		"LPT4", "LPT5", "LPT6", "LPT7",
		"LPT8", "LPT9"
	};

	for (std::string special_name : special_names)
	{
		touch_file(special_name, 10);
		TEST_CHECK(exists(special_name));
		lt::remove(special_name, ec);
		TEST_EQUAL(ec, error_code());
		TEST_CHECK(!exists(special_name));
	}

	auto [maximum_component_length, support_hard_links] = current_directory_caps();

	std::cout << "max file path component length: " << maximum_component_length << "\n"
		<< "support hard links: " << (support_hard_links?"yes":"no") << "\n";

	std::string long_dir_name;
	maximum_component_length -= 12;
	long_dir_name.resize(size_t(maximum_component_length));
	for (int i = 0; i < maximum_component_length; ++i)
		long_dir_name[i] = static_cast<char>((i % 26) + 'A');

	std::string long_file_name1 = combine_path(long_dir_name, long_dir_name);
	long_file_name1.back() = '1';
	std::string long_file_name2 = long_file_name1;
	long_file_name2.back() = '2';

	lt::create_directory(long_dir_name, ec);
	TEST_EQUAL(ec, error_code());
	if (ec)
	{
		std::cout << "create_directory \"" << long_dir_name << "\" failed: " << ec.message() << "\n";
		std::wcout << convert_to_native_path_string(long_dir_name) << L"\n";
	}
	TEST_CHECK(exists(long_dir_name));
	TEST_CHECK(lt::is_directory(long_dir_name, ec));
	TEST_EQUAL(ec, error_code());
	if (ec)
	{
		std::cout << "is_directory \"" << long_dir_name << "\" failed " << ec.message() << "\n";
		std::wcout << convert_to_native_path_string(long_dir_name) << L"\n";
	}

	touch_file(long_file_name1, 10);
	TEST_CHECK(exists(long_file_name1));

	lt::rename(long_file_name1, long_file_name2, ec);
	TEST_EQUAL(ec, error_code());
	if (ec)
	{
		std::cout << "rename \"" << long_file_name1 << "\" failed " << ec.message() << "\n";
		std::wcout << convert_to_native_path_string(long_file_name1) << L"\n";
	}
	TEST_CHECK(!exists(long_file_name1));
	TEST_CHECK(exists(long_file_name2));

	lt::storage_error se;
	lt::aux::copy_file_buffer buf;
	lt::aux::copy_file(long_file_name2, long_file_name1, se, buf);
	TEST_EQUAL(se.ec, error_code());
	if (se.ec)
	{
		std::cout << "copy_file \"" << long_file_name2 << "\" failed " << se.ec.message() << "\n";
		std::wcout << convert_to_native_path_string(long_file_name2) << L"\n";
	}
	TEST_CHECK(exists(long_file_name1));

	std::set<std::string> files;

	for (lt::aux::directory i(long_dir_name, ec); !i.done(); i.next(ec))
	{
		std::string f = i.file();
		files.insert(f);
	}

	TEST_EQUAL(files.size(), 4);

	lt::remove(long_file_name1, ec);
	TEST_EQUAL(ec, error_code());
	if (ec)
	{
		std::cout << "remove \"" << long_file_name1 << "\" failed " << ec.message() << "\n";
		std::wcout << convert_to_native_path_string(long_file_name1) << L"\n";
	}
	TEST_CHECK(!exists(long_file_name1));

	if (support_hard_links)
	{
		lt::hard_link(long_file_name2, long_file_name1, ec);
		TEST_EQUAL(ec, error_code());
		TEST_CHECK(exists(long_file_name1));

		lt::remove(long_file_name1, ec);
		TEST_EQUAL(ec, error_code());
		TEST_CHECK(!exists(long_file_name1));
	}
}

TORRENT_TEST(unc_paths)
{
	std::string const reserved_name = "con";
	error_code ec;
	{
		aux::file_handle f(reserved_name, 0, aux::open_mode::write);
		TEST_CHECK(!ec);
	}
	remove(reserved_name, ec);
	TEST_CHECK(!ec);
}

#endif

TORRENT_TEST(to_file_open_mode)
{
	TEST_CHECK(aux::to_file_open_mode(aux::open_mode::write, false)
		== (file_open_mode::read_write | file_open_mode::random_access));
	TEST_CHECK(aux::to_file_open_mode({}, false)
		== (file_open_mode::read_only | file_open_mode::random_access));
	TEST_CHECK(aux::to_file_open_mode(aux::open_mode::no_atime, false)
		== (file_open_mode::read_only | file_open_mode::no_atime | file_open_mode::random_access));
	TEST_CHECK(aux::to_file_open_mode(aux::open_mode::write | aux::open_mode::no_atime, false)
		== (file_open_mode::read_write | file_open_mode::no_atime | file_open_mode::random_access));
	TEST_CHECK(aux::to_file_open_mode(aux::open_mode::write, true)
		== (file_open_mode::read_write | file_open_mode::random_access | file_open_mode::mmapped));
	TEST_CHECK(aux::to_file_open_mode(aux::open_mode::sequential_access, false)
		== file_open_mode::read_only);
	TEST_CHECK(
		aux::to_file_open_mode(aux::open_mode::write | aux::open_mode::sequential_access, false)
		== file_open_mode::read_write);
}

TORRENT_TEST(same_file_entry)
{
	error_code ec;
	std::string const dir1 = "same_file_entry_dir1";
	std::string const dir2 = "same_file_entry_dir2";
	std::string const dir1_upper = "SAME_FILE_ENTRY_DIR1";
	std::string const file1 = combine_path(dir1, "alpha.txt");
	std::string const file1_upper = combine_path(dir1, "ALPHA.TXT");
	std::string const file1_dir_upper = combine_path(dir1_upper, "alpha.txt");
	std::string const file2 = combine_path(dir1, "beta.txt");
	std::string const link_same_dir = combine_path(dir1, "hard_same.txt");
	std::string const link_other_dir = combine_path(dir2, "hard_other.txt");
#if TORRENT_HAS_SYMLINK
	std::string const sym_to_file1 = combine_path(dir1, "sym_alpha.txt");
	std::string const sym_dangling = combine_path(dir1, "sym_dangling.txt");
#endif

	auto const cleanup = aux::scope_end([&] {
		error_code ignore;
		remove(file1, ignore);
		remove(file1_upper, ignore);
		remove(file2, ignore);
		remove(link_same_dir, ignore);
		remove(link_other_dir, ignore);
#if TORRENT_HAS_SYMLINK
		remove(sym_to_file1, ignore);
		remove(sym_dangling, ignore);
#endif
		remove(dir1, ignore);
		remove(dir2, ignore);
	});

	create_directories(dir1, ec);
	TEST_CHECK(!ec);
	create_directories(dir2, ec);
	TEST_CHECK(!ec);

	// non-existent paths never match
	TEST_CHECK(!same_file_entry(file1, file1));

	touch_file(file1, 10);
	touch_file(file2, 10);

	TEST_CHECK(same_file_entry(file1, file1));
	TEST_CHECK(!same_file_entry(file1, file2));
	TEST_CHECK(!same_file_entry(file1, dir1));

	// distinct hard links to the same inode must not be treated as the same entry
	hard_link(file1, link_same_dir, ec);
	TEST_EQUAL(ec, error_code());
	hard_link(file1, link_other_dir, ec);
	TEST_EQUAL(ec, error_code());
	TEST_CHECK(!same_file_entry(file1, link_same_dir));
	TEST_CHECK(!same_file_entry(file1, link_other_dir));

	// remove the in-directory hard link so dir1 holds a single entry for file1
	// while file1 still has nlink > 1 via link_other_dir
	remove(link_same_dir, ec);
	TEST_EQUAL(ec, error_code());

	if (exists(file1_upper))
	{
		// case-insensitive filesystem: case-only differences resolve to the same entry,
		// including when the file has another hard link in a different directory
		TEST_CHECK(same_file_entry(file1, file1_upper));
		TEST_CHECK(same_file_entry(file1, file1_dir_upper));
		TEST_CHECK(!same_file_entry(file1_upper, link_other_dir));
	}
	else
	{
		// case-sensitive filesystem: distinct files differing only in case must not match
		touch_file(file1_upper, 10);
		TEST_CHECK(!same_file_entry(file1, file1_upper));
	}

#if TORRENT_HAS_SYMLINK
	TEST_EQUAL(::symlink("alpha.txt", sym_to_file1.c_str()), 0);
	TEST_EQUAL(::symlink("does_not_exist", sym_dangling.c_str()), 0);
	TEST_CHECK(!same_file_entry(file1, sym_to_file1));
	TEST_CHECK(!same_file_entry(sym_to_file1, file1));
	TEST_CHECK(same_file_entry(sym_to_file1, sym_to_file1));
	TEST_CHECK(same_file_entry(sym_dangling, sym_dangling));
#endif
}
