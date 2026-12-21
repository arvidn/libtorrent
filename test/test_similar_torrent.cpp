/*

Copyright (c) 2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <filesystem>
#include "test.hpp"
#include "setup_transfer.hpp" // for load_file
#include "test_utils.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/flags.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/load_torrent.hpp"

#include <string>
#include <vector>

namespace filesystem = std::filesystem;

namespace {

using lt::operator""_bit;
using lt::operator""_sv;
using similar_test_t = lt::flags::bitfield_flag<std::uint32_t, struct similar_test_type_tag>;

namespace st
{
	constexpr similar_test_t no_files = 0_bit;
	constexpr similar_test_t seed_mode = 1_bit;
	constexpr similar_test_t alt_b = 2_bit;
	constexpr similar_test_t alt_a = 3_bit;
	constexpr similar_test_t magnet = 4_bit;
	constexpr similar_test_t collection = 5_bit;
	// files only in the first torrent, before the shared ones
	constexpr similar_test_t seed_extra = 6_bit;
	// files only in the second torrent, before the shared ones
	constexpr similar_test_t our_extra = 7_bit;
	// the first torrent is an SSL torrent
	constexpr similar_test_t seed_ssl = 8_bit;
	// the second torrent is an SSL torrent
	constexpr similar_test_t our_ssl = 9_bit;
	}

	void set_ssl_root_cert(lt::create_torrent& t)
	{
		std::vector<char> cert;
		lt::error_code ec;
		load_file(lt::combine_path("..", lt::combine_path("ssl", "root_ca_cert.pem")), cert, ec);
		TEST_CHECK(!ec);
		t.set_root_cert({cert.data(), cert.size()});
	}

	// these sort before "A" and "B", so they shift the shared files' indices even
	// with canonical file order
	void add_extra_files(
		std::string const& dir, int const num, std::vector<lt::create_file_entry>& fs)
	{
		for (int i = 0; i < num; ++i)
		{
			// a multiple of the piece size, to keep the following files aligned
			std::vector<char> buf(0x4000);
			lt::aux::random_bytes(buf);
			std::string const path = dir + "/" + std::to_string(i);
			{
				ofstream f(path.c_str());
				f.write(buf.data(), int(buf.size()));
			}
			fs.emplace_back(path, std::int64_t(buf.size()));
		}
	}

std::array<bool, 2> test(
	 similar_test_t const sflags
	, lt::create_flags_t const cflags1
	, lt::create_flags_t const cflags2)
{
	lt::error_code ec;
	lt::create_directories("./test-torrent-1", ec);
	TORRENT_ASSERT(!ec);

	std::vector<char> A(0x8000);
	std::vector<char> B(0x5000);
	lt::aux::random_bytes(A);
	lt::aux::random_bytes(B);

	std::vector<char> A_alt(0x8000);
	lt::aux::random_bytes(A_alt);
	std::vector<char> B_alt(0x5000);
	lt::aux::random_bytes(B_alt);

	{
		ofstream f("./test-torrent-1/A");
		f.write(A.data(), int(A.size()));
	}

	{
		ofstream f("./test-torrent-1/B");
		f.write(B.data(), int(B.size()));
	}

	auto t1 = [&] {
		std::vector<lt::create_file_entry> fs;
		if (sflags & st::seed_extra)
			add_extra_files("test-torrent-1", 1, fs);
		fs.emplace_back("test-torrent-1/A", std::int64_t(A.size()));
		fs.emplace_back("test-torrent-1/B", std::int64_t(B.size()));
		lt::create_torrent t(std::move(fs), 0, cflags1);
		lt::set_piece_hashes(t, ".");
		if (sflags & st::collection)
			t.add_collection("test collection");
		if (sflags & st::seed_ssl)
			set_ssl_root_cert(t);
		return lt::load_torrent_buffer(lt::bencode(t.generate())).ti;
	}();

	lt::create_directories("test-torrent-2", ec);
	TORRENT_ASSERT(!ec);

	if (sflags & st::alt_a)
	{
		ofstream f("test-torrent-2/A");
		f.write(A_alt.data(), int(A_alt.size()));
	}
	else
	{
		ofstream f("test-torrent-2/A");
		f.write(A.data(), int(A.size()));
	}

	if (sflags & st::alt_b)
	{
		ofstream f("test-torrent-2/B");
		f.write(B_alt.data(), int(B_alt.size()));
	}
	else
	{
		ofstream f("test-torrent-2/B");
		f.write(B.data(), int(B.size()));
	}

	auto t2 = [&] {
		std::vector<lt::create_file_entry> fs;
		// a different number than seed_extra, for the indices to differ when
		// both are set
		if (sflags & st::our_extra)
			add_extra_files("test-torrent-2", 2, fs);
		fs.emplace_back("test-torrent-2/A", std::int64_t(A.size()));
		fs.emplace_back("test-torrent-2/B", std::int64_t(B.size()));
		lt::create_torrent t(std::move(fs), 0, cflags2);
		lt::set_piece_hashes(t, ".");
		if (sflags & st::collection)
			t.add_collection("test collection");
		else
			t.add_similar_torrent(t1->info_hash());
		if (sflags & st::our_ssl)
			set_ssl_root_cert(t);
		return lt::load_torrent_buffer(lt::bencode(t.generate())).ti;
	}();

	if (sflags & st::no_files)
	{
		filesystem::remove_all("test-torrent-1");
	}

	filesystem::remove_all("test-torrent-2");

	lt::settings_pack pack;
	pack.set_bool(lt::settings_pack::enable_dht, false);
	pack.set_bool(lt::settings_pack::enable_lsd, false);
	pack.set_bool(lt::settings_pack::enable_natpmp, false);
	pack.set_bool(lt::settings_pack::enable_upnp, false);
	pack.set_int(lt::settings_pack::alert_mask, lt::alert::all_categories);
	lt::session ses(pack);

	lt::add_torrent_params atp;
	atp.flags &= ~lt::torrent_flags::auto_managed;
	atp.flags &= ~lt::torrent_flags::paused;

	if (sflags & st::seed_mode)
		atp.flags |= lt::torrent_flags::seed_mode;

	atp.ti = t1;
	atp.save_path = ".";
	lt::torrent_handle h1 = ses.add_torrent(atp);

	wait_for_seeding(ses, "1");

	if (sflags & st::magnet)
	{
		atp.ti.reset();
		atp.info_hashes = t2->info_hashes();
	}
	else
	{
		atp.ti = t2;
	}
	atp.flags &= ~lt::torrent_flags::seed_mode;
	lt::torrent_handle h2 = ses.add_torrent(atp);

	if (sflags & st::magnet)
	{
		h2.set_metadata(t2->info_section());
	}

	std::array<bool, 2> completed_files{{false, false}};

	// wait for torrent 2 to either start downloading or finish. While waiting,
	// record which files it completes
	auto const start_time = lt::clock_type::now();
	for (;;)
	{
		auto const done = print_alerts(ses, "2", false, false
			, [&](lt::alert const* al)
			{
				if (auto const* sc = lt::alert_cast<lt::state_changed_alert>(al))
				{
					return sc->handle == h2
						&& (sc->state == lt::torrent_status::seeding
						|| sc->state == lt::torrent_status::finished
						|| sc->state == lt::torrent_status::downloading);
				}
				if (auto const* fc = lt::alert_cast<lt::file_completed_alert>(al))
				{
					if (fc->handle != h2)
						return false;
					// index into completed_files by name, since extra files and
					// canonical file order shift the indices
					auto const name = t2->layout().file_name(fc->index);
					if (name == "A"_sv)
						completed_files[0] = true;
					else if (name == "B"_sv)
						completed_files[1] = true;
				}
				return false;
			}, false);
		if (done) break;

		if (lt::clock_type::now() - start_time > lt::seconds(5))
		{
			TEST_ERROR("timeout");
			break;
		}
		ses.wait_for_alert(lt::seconds(5));
	}

	return completed_files;
}

}

using bools = std::array<bool, 2>;

auto const v1 = lt::create_torrent::v1_only;
auto const v2 = lt::create_torrent::v2_only;
auto const canon = lt::create_torrent::canonical_files;

TORRENT_TEST(shared_files_v1_no_pad)
{
	// the first file will be aligned, and since its size is an even multiple of
	// the piece size, the second file will too
	TEST_CHECK(test({}, v1, v1) == bools({true, true}));
}

TORRENT_TEST(shared_files_v1)
{
	// with canonical files, all files are aligned
	TEST_CHECK(test({}, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_v1_collection)
{
	TEST_CHECK(test(st::collection, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_v1_magnet)
{
	TEST_CHECK(test(st::magnet, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_v1_magnet_collection)
{
	TEST_CHECK(test(st::magnet | st::collection, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_v2_magnet)
{
	TEST_CHECK(test(st::magnet, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_v2_magnet_collection)
{
	TEST_CHECK(test(st::magnet | st::collection, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_hybrid_magnet)
{
	TEST_CHECK(test(st::magnet, {}, {}) == bools({true, true}));
}

TORRENT_TEST(shared_files_v1_v2_magnet)
{
	TEST_CHECK(test(st::magnet, v1 | canon, v2) == bools({false, false}));
}

TORRENT_TEST(shared_files_seed_mode_v1)
{
	TEST_CHECK(test(st::seed_mode, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_seed_mode_v1_no_files)
{
	// no files on disk, just an (incorrect) promise of being in seed mode
	// creating the hard links will fail
	TEST_CHECK(test(st::no_files | st::seed_mode, v1 | canon, v1 | canon) == bools({false, false}));
}

TORRENT_TEST(single_shared_files_v1_b)
{
	TEST_CHECK(test(st::alt_b, v1 | canon, v1 | canon) == bools({true, false}));
}

TORRENT_TEST(single_shared_files_v1_a)
{
	TEST_CHECK(test(st::alt_a, v1 | canon, v1 | canon) == bools({false, true}));
}

TORRENT_TEST(shared_files_v1_v2)
{
	// v1 piece hashes cannot be compared to the v2 merkle roots
	TEST_CHECK(test({}, v1 | canon, v2) == bools({false, false}));
}

TORRENT_TEST(shared_files_v2)
{
	TEST_CHECK(test({}, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_v2_collection)
{
	TEST_CHECK(test(st::collection, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_seed_mode_v2)
{
	TEST_CHECK(test(st::seed_mode, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_seed_mode_v2_no_files)
{
	TEST_CHECK(test(st::no_files | st::seed_mode, v2, v2) == bools({false, false}));
}

TORRENT_TEST(single_shared_files_v2_b)
{
	TEST_CHECK(test(st::alt_b, v2, v2) == bools({true, false}));
}

TORRENT_TEST(single_shared_files_v2_a)
{
	TEST_CHECK(test(st::alt_a, v2, v2) == bools({false, true}));
}

TORRENT_TEST(shared_files_hybrid)
{
	TEST_CHECK(test({}, {}, {}) == bools({true, true}));
}

TORRENT_TEST(shared_files_hybrid_v2)
{
	TEST_CHECK(test({}, {}, v2) == bools({true, true}));
}

// the shared files are at different indices in the two torrents
TORRENT_TEST(shared_files_v1_seed_extra)
{
	TEST_CHECK(test(st::seed_extra, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_v1_our_extra)
{
	TEST_CHECK(test(st::our_extra, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_v1_both_extra)
{
	TEST_CHECK(test(st::seed_extra | st::our_extra, v1 | canon, v1 | canon) == bools({true, true}));
}

TORRENT_TEST(shared_files_v2_seed_extra)
{
	TEST_CHECK(test(st::seed_extra, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_v2_our_extra)
{
	TEST_CHECK(test(st::our_extra, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_v2_both_extra)
{
	TEST_CHECK(test(st::seed_extra | st::our_extra, v2, v2) == bools({true, true}));
}

TORRENT_TEST(shared_files_hybrid_seed_extra)
{
	TEST_CHECK(test(st::seed_extra, {}, {}) == bools({true, true}));
}

TORRENT_TEST(shared_files_hybrid_our_extra)
{
	TEST_CHECK(test(st::our_extra, {}, {}) == bools({true, true}));
}

TORRENT_TEST(shared_files_hybrid_both_extra)
{
	TEST_CHECK(test(st::seed_extra | st::our_extra, {}, {}) == bools({true, true}));
}

// SSL torrents don't share files with torrents outside their trust domain
TORRENT_TEST(shared_files_ssl_seed)
{
	TEST_CHECK(test(st::seed_ssl, v1 | canon, v1 | canon) == bools({false, false}));
	TEST_CHECK(
		test(st::seed_ssl | st::collection, v1 | canon, v1 | canon) == bools({false, false}));
	TEST_CHECK(test(st::seed_ssl | st::magnet, v2, v2) == bools({false, false}));
	TEST_CHECK(test(st::seed_ssl, {}, {}) == bools({false, false}));
}

TORRENT_TEST(shared_files_ssl_ours)
{
	TEST_CHECK(test(st::our_ssl, v1 | canon, v1 | canon) == bools({false, false}));
	TEST_CHECK(test(st::our_ssl | st::collection, v2, v2) == bools({false, false}));
}

// both torrents have the same root certificate, i.e. the same trust domain.
// Without SSL support the certificate can't be verified, so neither torrent
// shares files
TORRENT_TEST(shared_files_ssl_both)
{
#ifdef TORRENT_SSL_PEERS
	bool const shared = true;
#else
	bool const shared = false;
#endif
	TEST_CHECK(test(st::seed_ssl | st::our_ssl, v1 | canon, v1 | canon) == bools({shared, shared}));
	TEST_CHECK(test(st::seed_ssl | st::our_ssl, v2, v2) == bools({shared, shared}));
}
