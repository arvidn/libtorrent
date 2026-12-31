/*

Copyright (c) 2016, 2018, 2021, Alden Torres
Copyright (c) 2016-2022, Arvid Norberg
Copyright (c) 2017, Steven Siloti
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"
#include "test_utils.hpp"
#include "setup_transfer.hpp"

#include <vector>
#include <iostream>

#include "libtorrent/entry.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/read_resume_data.hpp"
#include "libtorrent/write_resume_data.hpp"
#include "libtorrent/load_torrent.hpp"

using namespace lt;

TORRENT_TEST(read_resume)
{
	entry rd;

	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "abcdefghijklmnopqrst";
	rd["pieces"] = "\x01\x01\x01\x01\x01\x01";

	rd["total_uploaded"] = 1337;
	rd["total_downloaded"] = 1338;
	rd["active_time"] = 1339;
	rd["seeding_time"] = 1340;
	rd["upload_rate_limit"] = 1343;
	rd["download_rate_limit"] = 1344;
	rd["max_connections"] = 1345;
	rd["max_uploads"] = 1346;
	rd["seed_mode"] = 0;
	rd["i2p"] = 0;
	rd["super_seeding"] = 0;
	rd["added_time"] = 1347;
	rd["completed_time"] = 1348;
	rd["finished_time"] = 1352;
	rd["last_seen_complete"] = 1353;
	rd["num_complete"] = 1354;
	rd["num_incomplete"] = 1355;
	rd["num_downloaded"] = 1356;

	rd["piece_priority"] = "\x01\x02\x03\x04\x05\x06";
	rd["auto_managed"] = 0;
	rd["sequential_download"] = 0;
	rd["paused"] = 0;

	add_torrent_params atp = read_resume_data(bencode(rd));

	TEST_EQUAL(atp.info_hashes.v1, sha1_hash("abcdefghijklmnopqrst"));
	TEST_EQUAL(atp.have_pieces.size(), 6);
	TEST_EQUAL(atp.have_pieces.count(), 6);

	TEST_EQUAL(atp.total_uploaded, 1337);
	TEST_EQUAL(atp.total_downloaded, 1338);
	TEST_EQUAL(atp.active_time, 1339);
	TEST_EQUAL(atp.seeding_time, 1340);
	TEST_EQUAL(atp.upload_limit, 1343);
	TEST_EQUAL(atp.download_limit, 1344);
	TEST_EQUAL(atp.max_connections, 1345);
	TEST_EQUAL(atp.max_uploads, 1346);

	torrent_flags_t const flags_mask
		= torrent_flags::seed_mode
		| torrent_flags::super_seeding
		| torrent_flags::auto_managed
		| torrent_flags::paused
		| torrent_flags::i2p_torrent
		| torrent_flags::sequential_download;

	TEST_CHECK(!(atp.flags & flags_mask));
	TEST_EQUAL(atp.added_time, 1347);
	TEST_EQUAL(atp.completed_time, 1348);
	TEST_EQUAL(atp.finished_time, 1352);
	TEST_EQUAL(atp.last_seen_complete, 1353);
	TEST_EQUAL(atp.num_complete, 1354);
	TEST_EQUAL(atp.num_incomplete, 1355);
	TEST_EQUAL(atp.num_downloaded, 1356);

	TEST_EQUAL(atp.piece_priorities.size(), 6);
	TEST_EQUAL(atp.piece_priorities[0], 1_pri);
	TEST_EQUAL(atp.piece_priorities[1], 2_pri);
	TEST_EQUAL(atp.piece_priorities[2], 3_pri);
	TEST_EQUAL(atp.piece_priorities[3], 4_pri);
	TEST_EQUAL(atp.piece_priorities[4], 5_pri);
	TEST_EQUAL(atp.piece_priorities[5], 6_pri);
}

TORRENT_TEST(read_resume_scrape_unknown)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "abcdefghijklmnopqrst";

	// missing keys
	{
		add_torrent_params const atp = read_resume_data(bencode(rd));
		TEST_EQUAL(atp.num_complete, -1);
		TEST_EQUAL(atp.num_incomplete, -1);
		TEST_EQUAL(atp.num_downloaded, -1);
	}

	// -1 means unknown
	rd["num_complete"] = -1;
	rd["num_incomplete"] = -1;
	rd["num_downloaded"] = -1;
	{
		add_torrent_params const atp = read_resume_data(bencode(rd));
		TEST_EQUAL(atp.num_complete, -1);
		TEST_EQUAL(atp.num_incomplete, -1);
		TEST_EQUAL(atp.num_downloaded, -1);
	}

	// older versions wrote the internal sentinel verbatim
	rd["num_complete"] = 0xffffff;
	rd["num_incomplete"] = 0xffffff;
	rd["num_downloaded"] = 0xffffff;
	{
		add_torrent_params const atp = read_resume_data(bencode(rd));
		TEST_EQUAL(atp.num_complete, -1);
		TEST_EQUAL(atp.num_incomplete, -1);
		TEST_EQUAL(atp.num_downloaded, -1);
	}
}

TORRENT_TEST(read_resume_missing_info_hash)
{
	entry rd;

	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	// missing info-hash

	error_code ec;
	add_torrent_params atp = read_resume_data(bencode(rd), ec);
	TEST_EQUAL(ec, error_code(errors::missing_info_hash));
}

TORRENT_TEST(read_resume_info_hash2)
{
	entry rd;

	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	// it's OK to *only* have a v2 hash
	rd["info-hash2"] = "01234567890123456789012345678901";

	error_code ec;
	add_torrent_params atp = read_resume_data(bencode(rd), ec);
	TEST_EQUAL(ec, error_code());
}

TORRENT_TEST(read_resume_missing_file_format)
{
	entry rd;

	// missing file-format
	rd["file-version"] = 1;
	rd["info-hash"] = "abcdefghijklmnopqrst";

	error_code ec;
	add_torrent_params atp = read_resume_data(bencode(rd), ec);
	TEST_EQUAL(ec, error_code(errors::invalid_file_tag));
}

TORRENT_TEST(read_resume_torrent)
{
	add_torrent_params p = generate_torrent();

	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = p.ti->info_hashes().v1.to_string();
	rd["info"] = bdecode(p.ti->info_section());

	// the info-hash field does not match the torrent in the "info" field, so it
	// will be ignored
	add_torrent_params atp = read_resume_data(bencode(rd));
	TEST_CHECK(atp.ti);

	TEST_EQUAL(atp.ti->info_hashes(), p.ti->info_hashes());
	TEST_EQUAL(atp.ti->name(), p.ti->name());
}

namespace {
// read back resume data of a torrent with duplicate filenames, saved with
// only the given renames in "mapped_files"
add_torrent_params read_back(add_torrent_params p, std::map<file_index_t, std::string> renamed)
{
	p.renamed_files = std::move(renamed);
	error_code ec;
	add_torrent_params ret = read_resume_data(write_resume_data_buf(p), ec);
	TEST_CHECK(!ec);
	TEST_CHECK(ret.ti);
	return ret;
}

// full-path deduplication resolves duplicates as renamed files, rather than
// renamed path elements
add_torrent_params make_full_path_dedup_torrent(std::vector<lt::create_file_entry> files)
{
	add_torrent_params const p =
		make_torrent(std::move(files), 16 * 1024, lt::create_torrent::v1_only);
	entry e;
	e["info"] = bdecode(p.ti->info_section());
	load_torrent_limits cfg;
	cfg.sanitize_flags = path_sanitize_flags::libtorrent_2_1;
	return load_torrent_buffer(bencode(e), cfg);
}
} // anonymous namespace

TORRENT_TEST(read_resume_duplicate_filenames)
{
	add_torrent_params const p = make_full_path_dedup_torrent(
		{{"dup/foo.txt", 1024}, {"dup/foo.txt", 1024}, {"dup/other.txt", 1024}});
	std::string const resolved_name = combine_path("dup", "foo.1.txt");
	TEST_CHECK(p.renamed_files == (std::map<file_index_t, std::string>{{1_file, resolved_name}}));

	// "mapped_files" missing the resolved name
	{
		add_torrent_params const atp = read_back(p, {});
		TEST_CHECK(atp.renamed_files == p.renamed_files);
#if TORRENT_ABI_VERSION < 4
		TEST_EQUAL(atp.ti->files().file_path(1_file), resolved_name);
#endif
	}

	// "mapped_files" with only an unrelated rename
	std::string const other_name = combine_path("dup", "renamed.txt");
	TEST_CHECK(read_back(p, {{2_file, other_name}}).renamed_files
		== (std::map<file_index_t, std::string>{{1_file, resolved_name}, {2_file, other_name}}));

	// "mapped_files" overrides the resolved name
	std::string const user_name = combine_path("dup", "bar.txt");
	{
		add_torrent_params const atp = read_back(p, {{1_file, user_name}});
		TEST_CHECK(atp.renamed_files == (std::map<file_index_t, std::string>{{1_file, user_name}}));
#if TORRENT_ABI_VERSION < 4
		TEST_EQUAL(atp.ti->files().file_path(1_file), user_name);
#endif
	}

	// "mapped_files" with more entries than there are files
	{
		std::string const bogus_name = combine_path("dup", "bogus.txt");
		add_torrent_params const atp = read_back(p, {{10_file, bogus_name}});
		TEST_CHECK(atp.renamed_files
			== (std::map<file_index_t, std::string>{
				{1_file, resolved_name}, {10_file, bogus_name}}));
#if TORRENT_ABI_VERSION < 4
		TEST_EQUAL(atp.ti->files().num_files(), 3);
		TEST_EQUAL(atp.ti->files().file_path(1_file), resolved_name);
#endif
	}
}

TORRENT_TEST(read_resume_duplicate_filenames_above_limit)
{
	// more duplicates than the default max_duplicate_filenames. Each pair
	// is one collision
	int const num_pairs = load_torrent_limits{}.max_duplicate_filenames + 1;
	std::vector<lt::create_file_entry> fs;
	for (int i = 0; i < num_pairs; ++i)
	{
		fs.emplace_back("dup/" + std::to_string(i), 1);
		fs.emplace_back("dup/" + std::to_string(i), 1);
	}
	lt::create_torrent t(std::move(fs), 16 * 1024, lt::create_torrent::v1_only);
	t.set_hash(0_piece, sha1_hash::max());
	load_torrent_limits cfg;
	cfg.max_duplicate_filenames = num_pairs;
	cfg.sanitize_flags = path_sanitize_flags::libtorrent_2_1;
	add_torrent_params const p = load_torrent_buffer(bencode(t.generate()), cfg);
	TEST_EQUAL(int(p.renamed_files.size()), num_pairs);

	// complete "mapped_files" is used as-is
	TEST_CHECK(read_back(p, p.renamed_files).renamed_files == p.renamed_files);

	// without "mapped_files" the duplicates can't be resolved, but the
	// resume data is still loaded
	TEST_CHECK(read_back(p, {}).renamed_files.empty());
}

TORRENT_TEST(mismatching_v1_hash)
{
	add_torrent_params p = generate_torrent();

	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "abababababababababab";
	rd["info-hash2"] = p.ti->info_hashes().v2;
	rd["info"] = bdecode(p.ti->info_section());

	std::vector<char> resume_data;
	bencode(std::back_inserter(resume_data), rd);

	// the info-hash field does not match the torrent in the "info" field, so it
	// will be ignored
	error_code ec;
	add_torrent_params atp = read_resume_data(resume_data, ec);
	TEST_CHECK(ec == errors::mismatching_info_hash);
}

TORRENT_TEST(mismatching_v2_hash)
{
	add_torrent_params p = generate_torrent();

	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = p.ti->info_hashes().v1;
	rd["info-hash2"] = "abababababababababababababababab";
	rd["info"] = bdecode(p.ti->info_section());

	std::vector<char> resume_data;
	bencode(std::back_inserter(resume_data), rd);

	// the info-hash field does not match the torrent in the "info" field, so it
	// will be ignored
	error_code ec;
	add_torrent_params atp = read_resume_data(resume_data, ec);
	TEST_CHECK(ec == errors::mismatching_info_hash);
}

namespace {

void test_roundtrip(add_torrent_params input)
{
	// in order to accept that certain bitfields round up to even 8 (bytes)
	// we round up the input bitfields
	input.have_pieces.resize(input.have_pieces.num_bytes() * 8);
	input.verified_pieces.resize(input.verified_pieces.num_bytes() * 8);
	for (auto& [p, b]: input.unfinished_pieces)
		b.resize(b.num_bytes() * 8);
	for (auto& b: input.merkle_tree_mask)
		b.resize(b.num_bytes() * 8);
	for (auto& b: input.verified_leaf_hashes)
		b.resize(b.num_bytes() * 8);

	auto b = write_resume_data_buf(input);
	error_code ec;
	auto const output = read_resume_data(b, ec);

	TEST_CHECK(input.merkle_trees == output.merkle_trees);
	TEST_CHECK(input.verified_leaf_hashes == output.verified_leaf_hashes);
	TEST_CHECK(input.merkle_tree_mask == output.merkle_tree_mask);
	TEST_CHECK(output.merkle_trees.size() == output.merkle_tree_mask.size());
	TEST_CHECK(output.merkle_trees.size() == output.verified_leaf_hashes.size());
	TEST_CHECK(input.file_priorities == output.file_priorities);
	TEST_CHECK(input.save_path == output.save_path);
	TEST_CHECK(input.part_file_dir == output.part_file_dir);
	TEST_CHECK(input.name == output.name);
	TEST_CHECK(input.trackers == output.trackers);
	TEST_CHECK(input.tracker_tiers == output.tracker_tiers);
	TEST_CHECK(input.info_hashes == output.info_hashes);
	TEST_CHECK(input.url_seeds == output.url_seeds);
	TEST_CHECK(input.unfinished_pieces == output.unfinished_pieces);
	TEST_CHECK(input.verified_pieces == output.verified_pieces);
	TEST_CHECK(input.piece_priorities == output.piece_priorities);
	TEST_CHECK(input.renamed_files == output.renamed_files);
	TEST_CHECK(input.comment == output.comment);
	TEST_CHECK(input.created_by == output.created_by);
	TEST_CHECK(input.num_complete == output.num_complete);
	TEST_CHECK(input.num_incomplete == output.num_incomplete);
	TEST_CHECK(input.num_downloaded == output.num_downloaded);

	auto const compare = write_resume_data_buf(output);
	TEST_CHECK(compare == b);
}

template <typename T>
lt::typed_bitfield<T> bits()
{
	lt::typed_bitfield<T> b;
	b.resize(19);
	b.set_bit(T(2));
	b.set_bit(T(6));
	b.set_bit(T(12));
	return b;
}

lt::bitfield bits()
{
	lt::bitfield b;
	b.resize(190);
	b.set_bit(2);
	b.set_bit(6);
	b.set_bit(12);
	b.set_bit(100);
	b.set_bit(103);
	return b;
}

template <typename T>
std::vector<T> vec()
{
	std::vector<T> ret;
	ret.resize(10);
	ret[0] = T(1);
	ret[1] = T(2);
	ret[5] = T(3);
	ret[7] = T(4);
	return ret;
}
}

TORRENT_TEST(round_trip_save_path)
{
	add_torrent_params atp;
	atp.save_path = "abc";
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_part_file_dir)
{
	add_torrent_params atp;
	atp.part_file_dir = "def";
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_have_pieces)
{
	add_torrent_params atp;
	atp.have_pieces = bits<piece_index_t>();
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_last_seen_complete)
{
	add_torrent_params atp;
	atp.last_seen_complete = 42;
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_scrape_data)
{
	add_torrent_params atp;
	atp.num_complete = 42;
	atp.num_incomplete = 43;
	atp.num_downloaded = 44;
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_verified_pieces)
{
	add_torrent_params atp;
	atp.verified_pieces = bits<piece_index_t>();
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_prios)
{
	add_torrent_params atp;
	atp.piece_priorities = vec<download_priority_t>();
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_unfinished)
{
	add_torrent_params atp;
	atp.unfinished_pieces = std::map<piece_index_t, bitfield>{{42_piece, bits()}};
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_trackers)
{
	add_torrent_params atp;
	atp.flags |= torrent_flags::deprecated_override_trackers;
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_name)
{
	add_torrent_params atp;
	atp.name = "foobar";
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_flags)
{
	torrent_flags_t const flags[] = {
		torrent_flags::seed_mode,
		torrent_flags::upload_mode,
		torrent_flags::share_mode,
		torrent_flags::apply_ip_filter,
		torrent_flags::paused,
		torrent_flags::auto_managed,
		torrent_flags::duplicate_is_error,
		torrent_flags::update_subscribe,
		torrent_flags::super_seeding,
		torrent_flags::sequential_download,
		torrent_flags::stop_when_ready,
#if TORRENT_ABI_VERSION < 4
		torrent_flags::override_trackers,
		torrent_flags::override_web_seeds,
#endif
		torrent_flags::need_save_resume,
		torrent_flags::disable_dht,
		torrent_flags::disable_lsd,
		torrent_flags::disable_pex,
#if TORRENT_USE_I2P
		torrent_flags::i2p_torrent,
#endif
		torrent_flags::allow_i2p_peers,
		torrent_flags::allow_clearnet_peers,
		torrent_flags::allow_i2p_peers | torrent_flags::allow_clearnet_peers,
	};

	for (auto const& f : flags)
	{
		add_torrent_params atp;
		atp.flags = f;
		test_roundtrip(atp);
	}
}

TORRENT_TEST(peer_network_flags)
{
	auto const network_flags = torrent_flags::allow_i2p_peers | torrent_flags::allow_clearnet_peers;
	for (auto const f : {torrent_flags_t{},
			 torrent_flags::allow_i2p_peers,
			 torrent_flags::allow_clearnet_peers,
			 network_flags})
	{
		add_torrent_params atp;
		atp.flags = f;
		auto const buf = write_resume_data_buf(atp);
		error_code ec;
		auto const out = read_resume_data(buf, ec);
		TEST_CHECK(!ec);
		TEST_CHECK((out.flags & network_flags) == f);
	}

	// resume data without the keys leaves the torrent in automatic mode,
	// which falls back to the i2p_torrent flag and allow_i2p_mixed
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "abcdefghijklmnopqrst";
	rd["i2p"] = 1;
	std::vector<char> buf;
	bencode(std::back_inserter(buf), rd);
	error_code ec;
	auto const out = read_resume_data(buf, ec);
	TEST_CHECK(!ec);
	TEST_CHECK(!(out.flags & network_flags));
}

TORRENT_TEST(round_trip_info_hash)
{
	add_torrent_params atp;
	atp.info_hashes.v2 = sha256_hash{"21212121212121212121212121212121"};
	test_roundtrip(atp);
	entry e = write_resume_data(atp);
	TEST_CHECK(e["info-hash2"] == "21212121212121212121212121212121");
}

TORRENT_TEST(round_trip_merkle_trees)
{
	add_torrent_params atp;
	atp.merkle_trees = aux::vector<std::vector<sha256_hash>, file_index_t>{
		{sha256_hash{"01010101010101010101010101010101"}, sha256_hash{"21212121212121212121212121212121"}}
		, {sha256_hash{"23232323232323232323232323232323"}, sha256_hash{"43434343434343434343434343434343"}}
		};
	atp.merkle_tree_mask = {{}, {}};
	atp.verified_leaf_hashes = {{}, {}};
	test_roundtrip(atp);
}

namespace {

bitfield make_bitfield(std::initializer_list<bool> init)
{
	bitfield ret(int(init.size()));
	int idx = 0;
	for (auto v : init)
	{
		if (v) ret.set_bit(idx);
		++idx;
	}
	return ret;
}

}

TORRENT_TEST(round_trip_merkle_tree_mask)
{
	add_torrent_params atp;
	atp.merkle_trees = aux::vector<std::vector<sha256_hash>, file_index_t>{
		{sha256_hash{"01010101010101010101010101010101"}, sha256_hash{"21212121212121212121212121212121"}}
		, {sha256_hash{"23232323232323232323232323232323"}, sha256_hash{"43434343434343434343434343434343"}}
		};
	atp.verified_leaf_hashes = {{}, {}};
	atp.merkle_tree_mask = aux::vector<bitfield, file_index_t>{
		make_bitfield({false, false, false, true, true, true, true}),
		make_bitfield({false, true, false, true, true, false, true})
	};
	test_roundtrip(atp);
}

TORRENT_TEST(round_trip_verified_leaf_hashes)
{
	add_torrent_params atp;
	atp.merkle_trees = aux::vector<std::vector<sha256_hash>, file_index_t>{
		{sha256_hash{"01010101010101010101010101010101"}},
		{sha256_hash{"12121212121212121212121212121212"}}};
	atp.merkle_tree_mask = {{}, {}};
	atp.verified_leaf_hashes = aux::vector<bitfield, file_index_t>{
		make_bitfield({true, true, false, false})
		, make_bitfield({false, true, false, true})};
	test_roundtrip(atp);
}

TORRENT_TEST(invalid_resume_version)
{
	entry ret;
	ret["file-format"] = "libtorrent resume file";
	ret["file-version"] = 0;
	ret["info-hash"] = "                    ";
	TEST_THROW(read_resume_data(bencode(ret)));

	ret["file-version"] = 3;
	TEST_THROW(read_resume_data(bencode(ret)));

	ret["file-version"] = 42;
	TEST_THROW(read_resume_data(bencode(ret)));
}

TORRENT_TEST(deprecated_pieces_field)
{
	entry ret;
	ret["file-format"] = "libtorrent resume file";
	ret["file-version"] = 1;
	ret["info-hash"] = "                    ";
	ret["pieces"] = std::string("\x02\x02\x00\x00\x00\x03\x02\x01\x03\x01", 10);
	add_torrent_params const atp = read_resume_data(bencode(ret));

	TEST_EQUAL(atp.have_pieces.get_bit(0_piece), false);
	TEST_EQUAL(atp.have_pieces.get_bit(1_piece), false);
	TEST_EQUAL(atp.have_pieces.get_bit(2_piece), false);
	TEST_EQUAL(atp.have_pieces.get_bit(3_piece), false);
	TEST_EQUAL(atp.have_pieces.get_bit(4_piece), false);
	TEST_EQUAL(atp.have_pieces.get_bit(5_piece), true);
	TEST_EQUAL(atp.have_pieces.get_bit(6_piece), false);
	TEST_EQUAL(atp.have_pieces.get_bit(7_piece), true);
	TEST_EQUAL(atp.have_pieces.get_bit(8_piece), true);
	TEST_EQUAL(atp.have_pieces.get_bit(9_piece), true);

	TEST_EQUAL(atp.verified_pieces.get_bit(0_piece), true);
	TEST_EQUAL(atp.verified_pieces.get_bit(1_piece), true);
	TEST_EQUAL(atp.verified_pieces.get_bit(2_piece), false);
	TEST_EQUAL(atp.verified_pieces.get_bit(3_piece), false);
	TEST_EQUAL(atp.verified_pieces.get_bit(4_piece), false);
	TEST_EQUAL(atp.verified_pieces.get_bit(5_piece), true);
	TEST_EQUAL(atp.verified_pieces.get_bit(6_piece), true);
	TEST_EQUAL(atp.verified_pieces.get_bit(7_piece), false);
	TEST_EQUAL(atp.verified_pieces.get_bit(8_piece), true);
	TEST_EQUAL(atp.verified_pieces.get_bit(9_piece), false);
}

TORRENT_TEST(deprecated_trees_fields)
{
	entry ret;
	ret["file-format"] = "libtorrent resume file";
	ret["file-version"] = 1;
	ret["info-hash"] = "                    ";
	auto& tree = ret["trees"].list();

	tree.emplace_back(entry::dictionary_t);
	auto& file = tree.back().dict();

	file["hashes"] = std::string();
	file["mask"] = "0001101010111";
	file["verified"] = "1110010101111";

	add_torrent_params const atp = read_resume_data(bencode(ret));

	TEST_CHECK(atp.merkle_tree_mask.at(0) == make_bitfield(
		{false, false, false, true, true, false, true, false, true, false, true, true, true}));

	TEST_CHECK(atp.verified_leaf_hashes.at(0) == make_bitfield(
		{true, true, true, false, false, true, false, true, false, true, true, true, true}));
}

TORRENT_TEST(verified_pieces_too_large)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "                    ";
	// each byte holds 8 bits, so this is 8 * 32 = 256 bits, well over the
	// 64-piece limit passed in below.
	rd["verified"] = std::string(32, '\xff');

	load_torrent_limits cfg;
	cfg.max_pieces = 64;

	error_code ec;
	read_resume_data(bencode(rd), ec, cfg);
	TEST_EQUAL(ec, error_code(errors::too_many_pieces_in_torrent));
	// the non-ec overload should turn that into an exception
	TEST_THROW(read_resume_data(bencode(rd), cfg));
}

TORRENT_TEST(have_pieces_too_large)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 2;
	rd["info-hash2"] = "01234567890123456789012345678901";
	rd["pieces"] = std::string(32, '\xff');

	load_torrent_limits cfg;
	cfg.max_pieces = 64;

	error_code ec;
	read_resume_data(bencode(rd), ec, cfg);
	TEST_EQUAL(ec, error_code(errors::too_many_pieces_in_torrent));
}

namespace {
std::vector<char> make_merkle_resume(std::size_t const mask_bytes, std::size_t const verified_bytes)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 2;
	rd["info-hash2"] = "01234567890123456789012345678901";
	auto& tree = rd["trees"].list();
	tree.emplace_back(entry::dictionary_t);
	auto& file = tree.back().dict();
	file["hashes"] = std::string();
	file["mask"] = std::string(mask_bytes, '\xff');
	file["verified"] = std::string(verified_bytes, '\xff');
	return bencode(rd);
}
} // anonymous namespace

// the merkle tree bitfields count tree nodes and blocks, not pieces. a file
// over 32 GiB has a mask larger than twice the default piece limit.
TORRENT_TEST(merkle_tree_bitfield_large)
{
	load_torrent_limits cfg;
	cfg.max_pieces = 64;

	error_code ec;
	auto const atp = read_resume_data(make_merkle_resume(1024, 512), ec, cfg);
	TEST_EQUAL(ec, error_code());
	TEST_EQUAL(atp.merkle_tree_mask.size(), 1);
	TEST_EQUAL(atp.merkle_tree_mask[file_index_t{0}].size(), 1024 * 8);
	TEST_EQUAL(atp.verified_leaf_hashes.size(), 1);
	TEST_EQUAL(atp.verified_leaf_hashes[file_index_t{0}].size(), 512 * 8);
}

// a >= 256 MiB string would overflow the int bit-count
TORRENT_TEST(merkle_tree_mask_overflow)
{
	error_code ec;
	read_resume_data(make_merkle_resume(std::size_t(1) << 28, 0), ec);
	TEST_EQUAL(ec, error_code(errors::too_many_pieces_in_torrent));
}

TORRENT_TEST(merkle_tree_verified_overflow)
{
	error_code ec;
	read_resume_data(make_merkle_resume(0, std::size_t(1) << 28), ec);
	TEST_EQUAL(ec, error_code(errors::too_many_pieces_in_torrent));
}

// the unfinished bitmask counts blocks in a piece, not pieces, so it's bounded
// only by what fits the int bit-count. a >= 256 MiB string would make
// (size * 8) overflow a signed int, which must be rejected rather than trigger
// undefined behavior. the buffer is built in memory, not saved to disk.
TORRENT_TEST(unfinished_bitmask_overflow)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "                    ";
	auto& unfinished = rd["unfinished"].list();
	unfinished.emplace_back(entry::dictionary_t);
	auto& piece = unfinished.back().dict();
	piece["piece"] = 0;
	piece["bitmask"] = std::string(std::size_t(1) << 28, '\xff');

	error_code ec;
	read_resume_data(bencode(rd), ec);
	TEST_EQUAL(ec, error_code(errors::too_many_pieces_in_torrent));
}

TORRENT_TEST(read_resume_tracker_control_characters)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "abcdefghijklmnopqrst";
	entry::list_type tier;
	// not a valid tracker URL, it is expected to be dropped
	tier.emplace_back(
		"http://127.0.0.1:8080/announce\r\n\r\nGET /admin HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
	tier.emplace_back("http://valid.com/announce");
	rd["trackers"].list().emplace_back(tier);

	add_torrent_params const atp = read_resume_data(bencode(rd));

	TEST_EQUAL(atp.trackers.size(), 1);
	TEST_EQUAL(atp.trackers[0], "http://valid.com/announce");
	TEST_EQUAL(atp.tracker_tiers.size(), 1);
}

TORRENT_TEST(read_resume_url_seed_control_characters)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = "abcdefghijklmnopqrst";
	auto& url_list = rd["url-list"].list();
	url_list.emplace_back("http://foo.com/bar\r\nX-Evil: 1");
	url_list.emplace_back("http://foo.com/baz");

	add_torrent_params const atp = read_resume_data(bencode(rd));

	TEST_EQUAL(atp.url_seeds.size(), 2);
	TEST_EQUAL(atp.url_seeds[0], "http://foo.com/bar%0d%0aX-Evil%3a%201");
	TEST_EQUAL(atp.url_seeds[1], "http://foo.com/baz");
}

TORRENT_TEST(read_resume_banned_peers)
{
	add_torrent_params atp;
	atp.info_hashes.v1 = sha1_hash("abcdefghijklmnopqrst");
	atp.banned_peers.push_back(tcp::endpoint(make_address("1.2.3.4"), 6881));
	atp.banned_peers.push_back(tcp::endpoint(make_address("5.6.7.8"), 6882));
	atp.banned_peers.push_back(tcp::endpoint(make_address("::1"), 6883));
	atp.banned_peers.push_back(tcp::endpoint(make_address("1234:5678::1"), 6884));

	auto const buf = write_resume_data_buf(atp);
	add_torrent_params const out = read_resume_data(buf);

	std::set<tcp::endpoint> const expected(atp.banned_peers.begin(), atp.banned_peers.end());
	std::set<tcp::endpoint> const actual(out.banned_peers.begin(), out.banned_peers.end());
	TEST_CHECK(expected == actual);
}
