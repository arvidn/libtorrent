/*

Copyright (c) 2014-2022, Arvid Norberg
Copyright (c) 2016, 2018, 2021, Alden Torres
Copyright (c) 2017, Steven Siloti
Copyright (c) 2020, AllSeeingEyeTolledEweSew
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <filesystem>
#include "libtorrent/session.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/entry.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/read_resume_data.hpp"
#include "libtorrent/write_resume_data.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/file.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/load_torrent.hpp"
#include "libtorrent/bdecode.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/merkle.hpp"
#include "setup_transfer.hpp"
#include "test_utils.hpp"

#include <iostream>

#include "test.hpp"
#include "test_utils.hpp"
#include "settings.hpp"
#include "setup_transfer.hpp"
#include "settings.hpp"

#ifdef TORRENT_WINDOWS
#define SEP "\\"
#else
#define SEP "/"
#endif
using namespace lt;
namespace filesystem = std::filesystem;

namespace {

torrent_flags_t const flags_mask
	= torrent_flags::sequential_download
	| torrent_flags::paused
	| torrent_flags::auto_managed
	| torrent_flags::seed_mode
	| torrent_flags::super_seeding
	| torrent_flags::share_mode
	| torrent_flags::upload_mode
	| torrent_flags::apply_ip_filter
	| torrent_flags::i2p_torrent;

std::vector<char> generate_resume_data(torrent_info const* ti
	, char const* file_priorities = "")
{
	entry rd;

	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = ti->info_hashes().v1.to_string();
	rd["blocks per piece"] = std::max(1, ti->piece_length() / 0x4000);
	rd["pieces"] = std::string(std::size_t(ti->num_pieces()), '\x01');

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
	rd["last_download"] = time(nullptr) - 1350;
	rd["last_upload"] = time(nullptr) - 1351;
	rd["finished_time"] = 1352;
	rd["last_seen_complete"] = 1353;
	rd["num_complete"] = 1354;
	rd["num_incomplete"] = 1355;
	rd["num_downloaded"] = 1356;
	if (file_priorities && file_priorities[0])
	{
		entry::list_type& file_prio = rd["file_priority"].list();
		for (int i = 0; file_priorities[i]; ++i)
			file_prio.push_back(entry(file_priorities[i] - '0'));
	}

	rd["piece_priority"] = std::string(std::size_t(ti->num_pieces()), '\x01');
	rd["auto_managed"] = 0;
	rd["sequential_download"] = 0;
	rd["paused"] = 0;
	entry::list_type& trackers = rd["trackers"].list();
	trackers.push_back(entry(entry::list_t));
	trackers.back().list().push_back(entry("http://resume-data-tracker.com/announce"));
	entry::list_type& url_list = rd["url-list"].list();
	url_list.push_back(entry("http://resume-data-url-seed.com"));

	entry::list_type& httpseeds = rd["httpseeds"].list();
	httpseeds.push_back(entry("http://resume-data-http-seed.com"));

#ifdef TORRENT_WINDOWS
	rd["save_path"] = "c:\\resume_data save_path";
#else
	rd["save_path"] = "/resume_data save_path";
#endif

	std::vector<char> const ret = bencode(rd);

	std::printf("%s\n", rd.to_string().c_str());

	return ret;
}

torrent_handle test_resume_flags(lt::session& ses
	, torrent_flags_t const flags = torrent_flags_t{}
	, char const* file_priorities = "1111", char const* resume_file_prio = ""
	, bool const test_deprecated = false)
{
	bool const with_files = (flags & torrent_flags::seed_mode) && !(flags & torrent_flags::no_verify_files);
	add_torrent_params atp = generate_torrent(with_files);
	auto ti = atp.ti;

	std::vector<char> rd = generate_resume_data(ti.get(), resume_file_prio);
	TORRENT_UNUSED(test_deprecated);
	add_torrent_params p;
#if TORRENT_ABI_VERSION == 1
	if (test_deprecated)
	{
		p.resume_data.swap(rd);

		p.trackers.push_back("http://add-torrent-params-tracker.com/announce");
		p.url_seeds.push_back("http://add-torrent-params-url-seed.com");

		p.max_uploads = 1;
		p.max_connections = 2;
		p.upload_limit = 3;
		p.download_limit = 4;
	}
	else
#endif
	{
		p = read_resume_data(rd);
	}

	p.ti = ti;
	p.flags = flags;

	if (with_files)
	{
		p.save_path = ".";
	}
	else
	{
#ifdef TORRENT_WINDOWS
		p.save_path = "c:\\add_torrent_params save_path";
#else
		p.save_path = "/add_torrent_params save_path";
#endif
	}

	if (file_priorities[0])
	{
		aux::vector<download_priority_t, file_index_t> priorities_vector;
		for (int i = 0; file_priorities[i]; ++i)
			priorities_vector.push_back(download_priority_t(aux::numeric_cast<std::uint8_t>(file_priorities[i] - '0')));

		p.file_priorities = priorities_vector;
	}

	torrent_handle h = ses.add_torrent(p);
	torrent_status s = h.status();
	TEST_EQUAL(s.info_hashes, ti->info_hashes());
	return h;
}

void default_tests(torrent_status const& s, lt::time_point const time_now)
{
	TORRENT_UNUSED(time_now);
	// allow some slack in the time stamps since they are reported as
	// relative times. If the computer is busy while running the unit test
	// or running under valgrind it may take several seconds
#if TORRENT_ABI_VERSION == 1
	TEST_CHECK(s.active_time >= 1339);
	TEST_CHECK(s.active_time < 1339 + 10);

	std::cout << "time since download: " << s.time_since_download << std::endl;
	TEST_CHECK(s.time_since_download >= 1350 - 3);
	TEST_CHECK(s.time_since_download <= 1350 + 2);

	std::cout << "time since upload: " << s.time_since_upload << std::endl;
	TEST_CHECK(s.time_since_upload >= 1351 - 3);
	TEST_CHECK(s.time_since_upload <= 1351 + 2);

	TEST_CHECK(s.finished_time < 1352 + 2);
	TEST_CHECK(s.finished_time >= 1352);
#endif

	using lt::seconds;
	TEST_CHECK(s.finished_duration < seconds(1352 + 2));
	TEST_CHECK(s.seeding_duration < seconds(1340 + 2));
	TEST_CHECK(s.active_duration >= seconds(1339));
	TEST_CHECK(s.active_duration < seconds(1339 + 10));

	TEST_CHECK(s.added_time < 1347 + 2);
	TEST_CHECK(s.added_time >= 1347);
	TEST_CHECK(s.completed_time < 1348 + 2);
	TEST_CHECK(s.completed_time >= 1348);

	auto const now = lt::clock_type::now();
	std::cout << "now: " << now.time_since_epoch().count() << std::endl;
	std::cout << "last_download: " << s.last_download.time_since_epoch().count() << std::endl;
	TEST_CHECK(s.last_download <= now - lt::seconds(1350 - 3));
	TEST_CHECK(s.last_download >= now - lt::seconds(1350 + 2));

	std::cout << "last_upload: " << s.last_upload.time_since_epoch().count() << std::endl;
	TEST_CHECK(s.last_upload <= now - lt::seconds(1351 - 3));
	TEST_CHECK(s.last_upload >= now - lt::seconds(1351 + 2));

	TEST_EQUAL(s.last_seen_complete, 1353);
	TEST_EQUAL(s.num_complete, 1354);
	TEST_EQUAL(s.num_incomplete, 1355);
}

void test_piece_priorities(bool test_deprecated = false)
{
	lt::session ses(settings());
	add_torrent_params p = generate_torrent();
	auto ti = p.ti;
	p.save_path = ".";
	torrent_handle h = ses.add_torrent(p);

	h.piece_priority(0_piece, 0_pri);
	h.piece_priority(ti->last_piece(), 0_pri);

	h.save_resume_data();
	alert const* a = wait_for_alert(ses, save_resume_data_alert::alert_type);

	TEST_CHECK(a);
	save_resume_data_alert const* ra = alert_cast<save_resume_data_alert>(a);
	TEST_CHECK(ra);
	if (ra)
	{
		auto const prios = ra->params.piece_priorities;
		TEST_EQUAL(int(prios.size()), ti->num_pieces());
		TEST_EQUAL(prios[0], 0_pri);
		TEST_EQUAL(prios[1], 4_pri);
		TEST_EQUAL(prios[std::size_t(ti->num_pieces() - 1)], 0_pri);

		std::vector<char> resume_data = write_resume_data_buf(ra->params);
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
			p.ti = ti;
			p.save_path = ".";
		}
	}

	ses.remove_torrent(h);

	// now, make sure the piece priorities are loaded correctly
	h = ses.add_torrent(p);

	TEST_EQUAL(h.piece_priority(0_piece), 0_pri);
	TEST_EQUAL(h.piece_priority(1_piece), 4_pri);
	TEST_EQUAL(h.piece_priority(ti->last_piece()), 0_pri);
}

} // anonymous namespace

#if TORRENT_ABI_VERSION == 1
TORRENT_TEST(piece_priorities_deprecated)
{
	test_piece_priorities(true);
}

TORRENT_TEST(prioritize_pieces_deprecated_pair_overload)
{
	lt::session ses(settings());
	add_torrent_params p = generate_torrent();
	auto ti = p.ti;
	p.save_path = ".";
	torrent_handle h = ses.add_torrent(p);

	h.prioritize_pieces(
		std::vector<std::pair<piece_index_t, int>>{{2_piece, 2}, {3_piece, 2}, {4_piece, 2}});

	h.prioritize_pieces(std::vector<std::pair<piece_index_t, int>>{{0_piece, int(dont_download)},
		{1_piece, int(top_priority)},
		{2_piece, 256},
		{3_piece, -1},
		{4_piece, int(top_priority) + 1},
		{ti->last_piece(), 6}});

	TEST_EQUAL(h.piece_priority(0_piece), dont_download);
	TEST_EQUAL(h.piece_priority(1_piece), top_priority);
	TEST_EQUAL(h.piece_priority(2_piece), 2_pri);
	TEST_EQUAL(h.piece_priority(3_piece), 2_pri);
	TEST_EQUAL(h.piece_priority(4_piece), 2_pri);
	TEST_EQUAL(h.piece_priority(ti->last_piece()), 6_pri);
}
#endif

TORRENT_TEST(piece_priorities)
{
	test_piece_priorities();
}

// renamed_path_elements round-trips through write_resume_data()/
// read_resume_data() as its own "mapped_path_elements" dict, independent
// of renamed_files' "mapped_files" list: a plain add_torrent_params, no
// session needed, since this only exercises the bencode read/write side
// (path_sanitize_flags::deduplicate_per_directory's actual collision
// resolution is covered in test_torrent_info.cpp/test_sanitizer.cpp).
TORRENT_TEST(renamed_path_elements_resume_round_trip)
{
	add_torrent_params const atp = generate_torrent();
	add_torrent_params p;
	p.ti = atp.ti;
	// file 0's own leaf: guaranteed valid regardless of this torrent's
	// tree shape, unlike an arbitrary hard-coded path_index_t
	path_index_t const leaf = p.ti->layout().file_path_element(file_index_t(0));
	p.renamed_path_elements[leaf] = "renamed-element";

	std::vector<char> const resume_data = write_resume_data_buf(p);
	add_torrent_params const loaded = read_resume_data(resume_data);

	TEST_EQUAL(loaded.renamed_path_elements.size(), 1);
	auto const it = loaded.renamed_path_elements.find(leaf);
	TEST_CHECK(it != loaded.renamed_path_elements.end());
	if (it != loaded.renamed_path_elements.end())
		TEST_EQUAL(it->second, "renamed-element");

	renamed_files renamed;
	renamed.import_path_elements(p.ti->layout(), loaded.renamed_path_elements);
	filenames const names(p.ti->layout(), renamed);
	TEST_EQUAL(names.file_name(file_index_t(0)), "renamed-element");
}

TORRENT_TEST(test_non_metadata)
{
	lt::session ses(settings());
	// this test torrent contain a tracker:
	// http://torrent-file-tracker.com/announce

	// and a URL seed:
	// http://torrent-file-url-seed.com

	add_torrent_params p = generate_torrent();
	auto ti = p.ti;
	p.save_path = ".";
	torrent_handle h = ses.add_torrent(p);

	h.replace_trackers(
		std::vector<lt::announce_entry>{announce_entry{"http://torrent-file-tracker2.com/announce"}}
	);
	h.remove_url_seed("http://torrent-file-url-seed.com/");
	h.add_url_seed("http://torrent.com/");

	TEST_EQUAL(p.comment, "test comment");
	TEST_EQUAL(p.created_by, "libtorrent test");
	auto const creation_date = p.creation_date;
#if TORRENT_ABI_VERSION < 4
	TEST_EQUAL(ti->creation_date(), creation_date);
#endif

	h.save_resume_data(torrent_handle::save_info_dict);
	alert const* a = wait_for_alert(ses, save_resume_data_alert::alert_type);

	TEST_CHECK(a);
	save_resume_data_alert const* ra = alert_cast<save_resume_data_alert>(a);
	TEST_CHECK(ra);
	if (ra)
	{
		auto const& atp = ra->params;
		TEST_CHECK(
			atp.trackers == std::vector<std::string>{"http://torrent-file-tracker2.com/announce"}
		);
		TEST_CHECK(atp.url_seeds == std::vector<std::string>{"http://torrent.com/"});
		TEST_CHECK(atp.ti);
		TEST_EQUAL(atp.comment, "test comment");
		TEST_EQUAL(atp.created_by, "libtorrent test");
		TEST_EQUAL(atp.creation_date, creation_date);
#if TORRENT_ABI_VERSION < 4
		TEST_EQUAL(atp.ti->creation_date(), creation_date);
#endif

		std::vector<char> resume_data = write_resume_data_buf(atp);
		p = read_resume_data(resume_data);
		p.ti = ti;
		p.save_path = ".";
	}

	ses.remove_torrent(h);

	// now, make sure the fields are restored correctly
	h = ses.add_torrent(p);

	TEST_EQUAL(h.trackers().size(), 1);
	TEST_EQUAL(h.trackers().at(0).url, "http://torrent-file-tracker2.com/announce");
	TEST_CHECK(h.url_seeds() == std::set<std::string>{"http://torrent.com/"});
	auto t = h.status().torrent_file.lock();
#if TORRENT_ABI_VERSION < 4
	TEST_EQUAL(t->creation_date(), creation_date);
#endif
}

TORRENT_TEST(test_remove_trackers)
{
	lt::session ses(settings());
	// this test torrent contain a tracker:
	// http://torrent-file-tracker.com/announce

	add_torrent_params p = generate_torrent();
	auto ti = p.ti;
	p.save_path = ".";
	torrent_handle h = ses.add_torrent(p);

	h.replace_trackers(std::vector<lt::announce_entry>{});

	h.save_resume_data(torrent_handle::save_info_dict);
	alert const* a = wait_for_alert(ses, save_resume_data_alert::alert_type);

	TEST_CHECK(a);
	save_resume_data_alert const* ra = alert_cast<save_resume_data_alert>(a);
	TEST_CHECK(ra);
	if (ra)
	{
		auto const& atp = ra->params;
		TEST_EQUAL(atp.trackers.size(), 0);

		std::vector<char> resume_data = write_resume_data_buf(atp);
		p = read_resume_data(resume_data);
		p.ti = ti;
		p.save_path = ".";
	}

	ses.remove_torrent(h);

	// now, make sure the fields are restored correctly
	h = ses.add_torrent(p);

	TEST_EQUAL(h.trackers().size(), 0);
}

TORRENT_TEST(test_remove_web_seed)
{
	lt::session ses(settings());
	// this test torrent contain a URL seed:
	// http://torrent-file-url-seed.com

	add_torrent_params p = generate_torrent();
	auto ti = p.ti;
	p.save_path = ".";
	torrent_handle h = ses.add_torrent(p);

	h.remove_url_seed("http://torrent-file-url-seed.com/");

	h.save_resume_data(torrent_handle::save_info_dict);
	alert const* a = wait_for_alert(ses, save_resume_data_alert::alert_type);

	TEST_CHECK(a);
	save_resume_data_alert const* ra = alert_cast<save_resume_data_alert>(a);
	TEST_CHECK(ra);
	if (ra)
	{
		auto const& atp = ra->params;
		TEST_CHECK(atp.url_seeds.size() == 0);

		std::vector<char> resume_data = write_resume_data_buf(atp);
		p = read_resume_data(resume_data);
		p.ti = ti;
		p.save_path = ".";
	}

	ses.remove_torrent(h);

	// now, make sure the fields are restored correctly
	h = ses.add_torrent(p);

	TEST_EQUAL(h.url_seeds().size(), 0);
}

TORRENT_TEST(piece_slots)
{
	// make sure the "pieces" field is correctly accepted from resume data
	add_torrent_params p = generate_torrent();
	auto ti = p.ti;

	error_code ec;
	create_directories("add_torrent_params_test" SEP "test_resume", ec);
	{
		std::vector<char> a(128 * 1024 * 8);
		std::vector<char> b(128 * 1024);
		ofstream("add_torrent_params_test" SEP "test_resume" SEP "tmp1").write(a.data(), std::streamsize(a.size()));
		ofstream("add_torrent_params_test" SEP "test_resume" SEP "tmp2").write(b.data(), std::streamsize(b.size()));
		ofstream("add_torrent_params_test" SEP "test_resume" SEP "tmp3").write(b.data(), std::streamsize(b.size()));
	}

	p.save_path = "add_torrent_params_test";

	p.have_pieces.resize(2);
	p.have_pieces.set_bit(0_piece);
	p.have_pieces.set_bit(1_piece);

	lt::session ses(settings());
	torrent_handle h = ses.add_torrent(p);

	wait_for_alert(ses, torrent_checked_alert::alert_type, "piece_slots");

	torrent_status s = h.status();
	print_alerts(ses, "ses");
	TEST_EQUAL(s.info_hashes, ti->info_hashes());
	TEST_EQUAL(s.pieces.size(), ti->num_pieces());
	TEST_CHECK(s.pieces.size() >= 4);
	TEST_EQUAL(s.pieces[0_piece], true);
	TEST_EQUAL(s.pieces[1_piece], true);
	TEST_EQUAL(s.pieces[2_piece], false);
	TEST_EQUAL(s.pieces[3_piece], false);

	// now save resume data and make sure the pieces are preserved correctly
	h.save_resume_data();
	alert const* a = wait_for_alert(ses, save_resume_data_alert::alert_type);

	TEST_CHECK(a);
	save_resume_data_alert const* ra = alert_cast<save_resume_data_alert>(a);
	TEST_CHECK(ra);
	if (ra)
	{
		auto const& pieces = ra->params.have_pieces;
		TEST_EQUAL(int(pieces.size()), ti->num_pieces());

		TEST_EQUAL(pieces[0_piece], true);
		TEST_EQUAL(pieces[1_piece], true);
		TEST_EQUAL(pieces[2_piece], false);
		TEST_EQUAL(pieces[3_piece], false);
	}
}

namespace {

void test_piece_slots_seed(settings_pack const& sett)
{
	// make sure the "pieces" field is correctly accepted from resume data
	add_torrent_params p = generate_torrent();
	auto ti = p.ti;

	error_code ec;
	create_directories(combine_path("add_torrent_params_test", "test_resume"), ec);
	{
		std::vector<char> a(128 * 1024 * 8);
		std::vector<char> b(128 * 1024);
		ofstream("add_torrent_params_test" SEP "test_resume" SEP "tmp1").write(a.data(), std::streamsize(a.size()));
		ofstream("add_torrent_params_test" SEP "test_resume" SEP "tmp2").write(b.data(), std::streamsize(b.size()));
		ofstream("add_torrent_params_test" SEP "test_resume" SEP "tmp3").write(b.data(), std::streamsize(b.size()));
	}

	p.ti = ti;
	p.save_path = "add_torrent_params_test";

	p.have_pieces.resize(ti->num_pieces(), true);

	lt::session ses(sett);
	torrent_handle h = ses.add_torrent(p);

	wait_for_alert(ses, torrent_checked_alert::alert_type, "piece_slots");

	torrent_status s = h.status();
	print_alerts(ses, "ses");
	TEST_EQUAL(s.info_hashes, ti->info_hashes());
	TEST_EQUAL(s.pieces.size(), ti->num_pieces());
	for (auto const i : ti->piece_range())
	{
		TEST_EQUAL(s.pieces[i], true);
	}

	TEST_EQUAL(s.is_seeding, true);

	// now save resume data and make sure it reflects that we're a seed
	h.save_resume_data();
	alert const* a = wait_for_alert(ses, save_resume_data_alert::alert_type);

	TEST_CHECK(a);
	save_resume_data_alert const* ra = alert_cast<save_resume_data_alert>(a);
	TEST_CHECK(ra);
	if (ra)
	{
		auto const& pieces = ra->params.have_pieces;
		TEST_EQUAL(int(pieces.size()), ti->num_pieces());

		for (auto const i : ti->piece_range())
		{
			TEST_EQUAL(pieces[i], true);
		}
	}
}

} // anonymous namespace

TORRENT_TEST(piece_slots_seed)
{
	test_piece_slots_seed(settings());
}

TORRENT_TEST(piece_slots_seed_suggest_cache)
{
	settings_pack sett = settings();
	sett.set_int(settings_pack::suggest_mode, settings_pack::suggest_read_cache);
	test_piece_slots_seed(sett);
}

// TODO: test what happens when loading a resume file with both piece priorities
// and file priorities (file prio should take precedence)

// TODO: make sure a resume file only ever contain file priorities OR piece
// priorities. Never both.

// TODO: generally save

#if TORRENT_ABI_VERSION == 1
TORRENT_TEST(file_priorities_default_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses
		, {}, "", "", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 4);
	TEST_EQUAL(file_priorities[1], 4);
	TEST_EQUAL(file_priorities[2], 4);
}

// As long as the add_torrent_params priorities are empty, the file_priorities
// from the resume data should take effect
TORRENT_TEST(file_priorities_in_resume_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "", "123").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 1);
	TEST_EQUAL(file_priorities[1], 2);
	TEST_EQUAL(file_priorities[2], 3);
}

// if both resume data and add_torrent_params has file_priorities, the
// add_torrent_params one take precedence
TORRENT_TEST(file_priorities_in_resume_and_params_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "456", "123").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 4);
	TEST_EQUAL(file_priorities[1], 5);
	TEST_EQUAL(file_priorities[2], 6);
}

// if we set flag_override_resume_data, it should no affect file priorities
TORRENT_TEST(file_priorities_override_resume_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses
		, add_torrent_params::flag_override_resume_data, "", "123").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 1);
	TEST_EQUAL(file_priorities[1], 2);
	TEST_EQUAL(file_priorities[2], 3);
}

#ifndef TORRENT_DISABLE_SHARE_MODE
TORRENT_TEST(file_priorities_resume_share_mode_deprecated)
{
	// in share mode file priorities should always be 0
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses,
		torrent_flags::share_mode, "", "123", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 0);
	TEST_EQUAL(file_priorities[1], 0);
	TEST_EQUAL(file_priorities[2], 0);
}

TORRENT_TEST(file_priorities_share_mode_deprecated)
{
	// in share mode file priorities should always be 0
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses,
		torrent_flags::share_mode, "123", "", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 0);
	TEST_EQUAL(file_priorities[1], 0);
	TEST_EQUAL(file_priorities[2], 0);
}
#endif

TORRENT_TEST(resume_save_load_deprecated)
{
	lt::session ses(settings());
	torrent_handle h = test_resume_flags(ses, {}, "123", "", true);

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type
		, "resume_save_load"));

	TEST_CHECK(a);
	if (a == nullptr) return;

	auto const l = a->params.file_priorities;

	TEST_EQUAL(l.size(), 3);
	TEST_EQUAL(l[0], 1);
	TEST_EQUAL(l[1], 2);
	TEST_EQUAL(l[2], 3);
}

TORRENT_TEST(resume_save_load_resume_deprecated)
{
	lt::session ses(settings());
	torrent_handle h = test_resume_flags(ses, {}, "", "123", true);

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type
		, "resume_save_load"));

	TEST_CHECK(a);
	if (a == nullptr) return;

	auto const l = a->params.file_priorities;

	TEST_EQUAL(l.size(), 3);
	TEST_EQUAL(l[0], 1);
	TEST_EQUAL(l[1], 2);
	TEST_EQUAL(l[2], 3);
}

TORRENT_TEST(file_priorities_resume_override_deprecated)
{
	// make sure that an empty file_priorities vector in add_torrent_params won't
	// override the resume data file priorities, even when override resume data
	// flag is set.
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses,
		torrent_flags::override_resume_data, "", "123", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 1);
	TEST_EQUAL(file_priorities[1], 2);
	TEST_EQUAL(file_priorities[2], 3);
}

TORRENT_TEST(file_priorities_resume_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "", "123", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 1);
	TEST_EQUAL(file_priorities[1], 2);
	TEST_EQUAL(file_priorities[2], 3);
}

TORRENT_TEST(file_priorities1_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "010", "", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 0);
	TEST_EQUAL(file_priorities[1], 1);
	TEST_EQUAL(file_priorities[2], 0);

//#error save resume data and assert the file priorities are preserved
}

TORRENT_TEST(file_priorities2_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "123", "", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 1);
	TEST_EQUAL(file_priorities[1], 2);
	TEST_EQUAL(file_priorities[2], 3);
}

TORRENT_TEST(file_priorities3_deprecated)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "4321", "", true).get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 4);
	TEST_EQUAL(file_priorities[1], 3);
	TEST_EQUAL(file_priorities[2], 2);
}

TORRENT_TEST(plain_deprecated)
{
	lt::session ses(settings());

	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses, {}, "", "", true).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags_t{});
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

TORRENT_TEST(use_resume_save_path_deprecated)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::use_resume_save_path, "", "", true).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\resume_data save_path");
#else
	TEST_EQUAL(s.save_path, "/resume_data save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags_t{});
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

TORRENT_TEST(override_resume_data_deprecated)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::override_resume_data
		| torrent_flags::paused, "", "", true).status();

	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::paused);
	TEST_EQUAL(s.connections_limit, 2);
	TEST_EQUAL(s.uploads_limit, 1);
}

TORRENT_TEST(seed_mode_deprecated)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses, torrent_flags::override_resume_data
		| torrent_flags::seed_mode, "", "", true).status();
	default_tests(s, now);
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::seed_mode);
	TEST_EQUAL(s.connections_limit, 2);
	TEST_EQUAL(s.uploads_limit, 1);
}

TORRENT_TEST(upload_mode_deprecated)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::upload_mode, "", "", true).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::upload_mode);
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

#ifndef TORRENT_DISABLE_SHARE_MODE
TORRENT_TEST(share_mode_deprecated)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::override_resume_data
		| torrent_flags::share_mode, "", "", true).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::share_mode);
	TEST_EQUAL(s.connections_limit, 2);
	TEST_EQUAL(s.uploads_limit, 1);
}
#endif

TORRENT_TEST(auto_managed_deprecated)
{
	lt::session ses(settings());
	// resume data overrides the auto-managed flag
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::auto_managed, "", "", true).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags_t{});
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

TORRENT_TEST(paused_deprecated)
{
	lt::session ses(settings());
	// resume data overrides the paused flag
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses, torrent_flags::paused, "", "", true).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags_t{});
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);

	// TODO: test all other resume flags here too. This would require returning
	// more than just the torrent_status from test_resume_flags. Also http seeds
	// and trackers for instance
}

TORRENT_TEST(url_seed_resume_data_deprecated)
{
	// merge url seeds with resume data
	std::printf("flags: merge_resume_http_seeds\n");
	lt::session ses(settings());
	torrent_handle h = test_resume_flags(ses,
		torrent_flags::merge_resume_http_seeds, "", "", true);
	std::set<std::string> us = h.url_seeds();

	TEST_EQUAL(us.size(), 2);
	TEST_EQUAL(std::count(us.begin(), us.end(), "http://add-torrent-params-url-seed.com/"), 1);
	TEST_EQUAL(std::count(us.begin(), us.end(), "http://resume-data-url-seed.com/"), 1);

	// "http://torrent-file-url-seed.com/" is no longer part of torrent_info,
	// and so is no longer included when the torrent is added
}

TORRENT_TEST(resume_override_torrent_deprecated)
{
	// resume data overrides the .torrent_file
	std::printf("flags: no merge_resume_http_seed\n");
	lt::session ses(settings());
	torrent_handle h = test_resume_flags(ses,
		torrent_flags::merge_resume_trackers, "", "", true);
	std::set<std::string> us = h.url_seeds();

	TEST_EQUAL(us.size(), 1);
	TEST_EQUAL(std::count(us.begin(), us.end(), "http://resume-data-url-seed.com/"), 1);
}
#endif

TORRENT_TEST(file_priorities_default)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities
		= test_resume_flags(ses, {}, "", "").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 4_pri);
	TEST_EQUAL(file_priorities[1], 4_pri);
	TEST_EQUAL(file_priorities[2], 4_pri);
}

#ifndef TORRENT_DISABLE_SHARE_MODE
TORRENT_TEST(file_priorities_resume_share_mode)
{
	// in share mode file priorities should always be 0
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses
		, torrent_flags::share_mode, "", "123").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 0_pri);
	TEST_EQUAL(file_priorities[1], 0_pri);
	TEST_EQUAL(file_priorities[2], 0_pri);
}

TORRENT_TEST(file_priorities_share_mode)
{
	// in share mode file priorities should always be 0
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses
		, torrent_flags::share_mode, "123", "").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 0_pri);
	TEST_EQUAL(file_priorities[1], 0_pri);
	TEST_EQUAL(file_priorities[2], 0_pri);
}
#endif

namespace {

void test_zero_file_prio(bool test_deprecated = false, bool mix_prios = false)
{
	std::printf("test_file_prio\n");

	lt::session ses(settings());
	add_torrent_params p = generate_torrent();
	auto ti = p.ti;
	p.save_path = ".";

	entry rd;

	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = ti->info_hashes().v1.to_string();
	rd["blocks per piece"] = std::max(1, ti->piece_length() / 0x4000);

	// set file priorities to 0
	rd["file_priority"] = entry::list_type(100, entry(0));

	if (mix_prios)
		rd["pieces"] = std::string(std::size_t(ti->num_pieces()), '\x01');
	else
		rd["pieces"] = std::string(std::size_t(ti->num_pieces()), '\x00');

	// but set the piece priorities to 1. these take precedence
	if (mix_prios)
		rd["piece_priority"] = std::string(std::size_t(ti->num_pieces()), '\x01');

	std::vector<char> const resume_data = bencode(rd);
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
		p.ti = ti;
		p.save_path = ".";
	}

	torrent_handle h = ses.add_torrent(p);

	lt::torrent_status s = h.status();
	for (int i = 0; i < 40; ++i)
	{
		if (s.state != torrent_status::checking_files
			&& s.state != torrent_status::checking_resume_data)
			break;
		std::this_thread::sleep_for(lt::milliseconds(100));
		s = h.status();
	}

	// Once a torrent becomes seed, any piece- and file priorities are
	// forgotten and all bytes are considered "wanted". So, whether we "want"
	// all bytes here or not, depends on whether we're a seed
	if (mix_prios)
	{
		TEST_EQUAL(s.total_wanted, ti->total_size());
	}
	else
	{
		TEST_EQUAL(s.total_wanted, 0);
	}
}

} // anonymous namespace

#if TORRENT_ABI_VERSION == 1
TORRENT_TEST(zero_file_prio_deprecated)
{
	test_zero_file_prio(true);
}

TORRENT_TEST(mixing_file_and_piece_prio_deprecated)
{
	test_zero_file_prio(true, true);
}

TORRENT_TEST(backwards_compatible_resume_info_dict)
{
	// make sure the "info" dictionary is picked up correctly from the
	// resume data in backwards compatible mode

	add_torrent_params p = generate_torrent();
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["name"] = p.name;
	rd["info-hash"] = p.ti->info_hashes().v1;
	rd["info"] = bdecode(p.ti->info_section());
	std::vector<char> resume_data = bencode(rd);

	add_torrent_params atp;
	atp.resume_data = std::move(resume_data);
	atp.save_path = ".";

	session ses;
	torrent_handle h = ses.add_torrent(atp);
	auto torrent = h.torrent_file();
	TEST_CHECK(torrent->info_hashes() == p.ti->info_hashes());
	torrent_status s = h.status();
}

// same backwards-compatible mode as backwards_compatible_resume_info_dict
// above, but for renamed_path_elements: handle_backwards_compatible_
// resume_data() (session_handle.cpp) re-parses atp.resume_data with the
// current read_resume_data(), which already extracts renamed_path_elements
// correctly (see renamed_path_elements_resume_round_trip above), so this
// specifically exercises whether that map actually gets carried over into
// the add_torrent_params used to construct the torrent
TORRENT_TEST(backwards_compatible_resume_renamed_path_elements)
{
	add_torrent_params const seed = generate_torrent();
	path_index_t const leaf = seed.ti->layout().file_path_element(file_index_t(0));

	add_torrent_params p;
	p.ti = seed.ti;
	p.renamed_path_elements[leaf] = "renamed-element";
	std::vector<char> const resume_data = write_resume_data_buf(p);

	add_torrent_params atp;
	atp.resume_data = resume_data;
	atp.save_path = ".";

	session ses;
	torrent_handle h = ses.add_torrent(atp);
	renamed_files const rf = h.get_renamed_files();
	TEST_EQUAL(rf.path_elements().size(), 1);
	auto const it = rf.path_elements().find(leaf);
	TEST_CHECK(it != rf.path_elements().end());
	if (it != rf.path_elements().end())
		TEST_EQUAL(it->second, "renamed-element");
}
#endif

TORRENT_TEST(merkle_trees)
{
	lt::add_torrent_params p = generate_torrent();
	p.save_path = ".";

	auto const merkle_trees = p.merkle_trees;

	lt::session ses(settings());
	auto h = ses.add_torrent(p);

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type
		, "merkle_trees"));

	TEST_CHECK(a);
	if (a == nullptr) return;

	TEST_EQUAL(a->params.merkle_trees.size(), 3);
	TEST_EQUAL(a->params.merkle_tree_mask.size(), 3);

	auto const pl = h.piece_layers();

	auto const& fs = p.ti->layout();
	for (file_index_t const i : fs.file_range())
	{
		auto const idx = std::size_t(int(i));

		auto const& m = a->params.merkle_tree_mask[i];
		auto const& v = a->params.verified_leaf_hashes[i];
		auto const& t = a->params.merkle_trees[i];

		TEST_CHECK(std::count(m.begin(), m.end(), true) == int(t.size()));
		TEST_CHECK(merkle_trees[i] == t);

		lt::aux::merkle_tree tree(fs.file_num_blocks(i)
			, fs.blocks_per_piece(), fs.root_ptr(i));
		tree.load_sparse_tree(t, m, v);
		auto const piece_layer = tree.get_piece_layer();
		auto const& one_layer = pl[idx];
		TEST_CHECK(one_layer == piece_layer);
	}
}

// resume data written by older versions may contain the full block layer
// of the merkle trees. It should be loaded, but not written back
TORRENT_TEST(merkle_trees_block_layer_truncated)
{
	lt::add_torrent_params p = generate_torrent(true, true);
	p.save_path = ".";
	auto const& fs = p.ti->layout();

	// the test files are all zeros
	std::vector<char> const zeros(default_block_size);
	sha256_hash const block_hash = hasher256(zeros).final();

	p.merkle_trees.clear();
	p.merkle_tree_mask.clear();
	p.verified_leaf_hashes.clear();
	for (file_index_t const f : fs.file_range())
	{
		int const num_blocks = fs.file_num_blocks(f);
		int const num_leafs = merkle_num_leafs(num_blocks);
		int const first_leaf = merkle_first_leaf(num_leafs);
		bitfield mask(merkle_num_nodes(num_leafs));
		for (int i = first_leaf; i < first_leaf + num_blocks; ++i)
			mask.set_bit(i);
		p.merkle_trees.emplace_back(std::size_t(num_blocks), block_hash);
		p.merkle_tree_mask.push_back(std::move(mask));
		p.verified_leaf_hashes.emplace_back(num_blocks, true);
	}
	p.have_pieces.resize(p.ti->num_pieces(), true);

	lt::session ses(settings());
	auto const h = ses.add_torrent(p);
	wait_for_alert(ses, torrent_checked_alert::alert_type, "merkle_trees_block_layer_truncated");
	TEST_CHECK(h.status().is_seeding);

	auto const check_resume = [&] {
		h.save_resume_data();
		auto const* a = alert_cast<save_resume_data_alert>(wait_for_alert(
			ses, save_resume_data_alert::alert_type, "merkle_trees_block_layer_truncated"));
		TEST_CHECK(a);
		if (a == nullptr)
			return;

		auto const pl = h.piece_layers();
		TEST_EQUAL(a->params.verified_leaf_hashes.end_index(), fs.end_file());
		for (file_index_t const f : fs.file_range())
		{
			TEST_CHECK(a->params.verified_leaf_hashes[f].empty());
			auto const& m = a->params.merkle_tree_mask[f];
			int const first_leaf = merkle_first_leaf(merkle_num_leafs(fs.file_num_blocks(f)));
			TEST_CHECK(std::none_of(
				m.begin() + std::min(first_leaf, m.size()), m.end(), [](bool b) { return b; }));

			lt::aux::merkle_tree tree(fs.file_num_blocks(f), fs.blocks_per_piece(), fs.root_ptr(f));
			tree.load_sparse_tree(a->params.merkle_trees[f], m, a->params.verified_leaf_hashes[f]);
			TEST_CHECK(tree.get_piece_layer() == pl[std::size_t(int(f))]);
		}
	};
	check_resume();

	// the blocks are verified against the piece layer on a re-check
	h.force_recheck();
	wait_for_alert(ses, torrent_checked_alert::alert_type, "merkle_trees_block_layer_truncated");
	TEST_CHECK(h.status().is_seeding);
	TEST_EQUAL(h.status().num_pieces, p.ti->num_pieces());
	check_resume();
}

TORRENT_TEST(resume_info_dict)
{
	// make sure the "info" dictionary is picked up correctly from the
	// resume data

	add_torrent_params p = generate_torrent();
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["name"] = p.ti->name();
	rd["info-hash"] = p.ti->info_hashes().v1;
	rd["info"] = bdecode(p.ti->info_section());
	std::vector<char> const resume_data = bencode(rd);

	error_code ec;
	add_torrent_params atp = read_resume_data(resume_data, ec);
	TEST_CHECK(atp.ti->info_hashes() == p.ti->info_hashes());
}

namespace {

add_torrent_params sanitize_flags_fallback_for(
	add_torrent_params const& p, char const* const libtorrent_version)
{
	entry rd;
	rd["file-format"] = "libtorrent resume file";
	rd["name"] = p.ti->name();
	rd["info-hash"] = p.ti->info_hashes().v1;
	rd["info"] = bdecode(p.ti->info_section());
	if (libtorrent_version)
		rd["libtorrent-version"] = libtorrent_version;
	std::vector<char> const resume_data = bencode(rd);

	error_code ec;
	add_torrent_params atp = read_resume_data(resume_data, ec);
	TEST_CHECK(!ec);
	return atp;
}

} // anonymous namespace

TORRENT_TEST(sanitize_flags_missing_key_defaults_by_writer_version)
{
	// resume data written before path-sanitizer versioning existed has no
	// "sanitize_flags" key, so the ruleset in effect for it can only be
	// inferred, never known for certain, or an upgrade could silently
	// re-sanitize an existing torrent's files under different rules than
	// the ones used to create them on disk. libtorrent has recorded a
	// "libtorrent-version" string in resume data since 2017, which lets
	// libtorrent-2.0-vintage data (no unicode-formatting-character
	// filtering) be told apart from 2.1-vintage (filtered), rather than
	// assuming one of the two for both. Resume data old enough to lack
	// even "libtorrent-version" predates that (pre-2.0), so it falls back
	// to libtorrent_2_0, the more conservative of the two rulesets.
	//
	// every version predating "sanitize_flags" resolved duplicate
	// filenames by full path, case-insensitively, so those bits must be set
	// regardless of which ruleset is inferred.

	add_torrent_params const p = generate_torrent();

	{
		add_torrent_params const atp = sanitize_flags_fallback_for(p, nullptr);
		TEST_CHECK(atp.sanitize_flags == path_sanitize_flags::libtorrent_2_0);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::deduplicate_full_path);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::case_insensitive_deduplication);
	}
	{
		add_torrent_params const atp = sanitize_flags_fallback_for(p, "2.0.13.0");
		TEST_CHECK(atp.sanitize_flags == path_sanitize_flags::libtorrent_2_0);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::deduplicate_full_path);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::case_insensitive_deduplication);
	}
	{
		add_torrent_params const atp = sanitize_flags_fallback_for(p, "2.1.1.0");
		TEST_CHECK(atp.sanitize_flags == path_sanitize_flags::libtorrent_2_1);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::deduplicate_full_path);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::case_insensitive_deduplication);
	}
}

TORRENT_TEST(sanitize_flags_malformed_version_falls_back_safely)
{
	// a "libtorrent-version" field that's absent, empty, or not a
	// well-formed dotted version string must never crash or be
	// misread as a modern version; it must fall back to libtorrent_2_0,
	// the same conservative ruleset used when the field is missing
	// entirely.

	add_torrent_params const p = generate_torrent();

	char const* const malformed[] = {
		"", // present but empty
		"2", // no dot at all
		"garbage", // no dot, non-numeric
		"not.valid.ver", // has a dot, but non-numeric major
		"a.1.0.0", // non-numeric major
		"2.b.0.0", // non-numeric minor
		".1.0.0", // empty major
		"2..0.0", // empty minor
		"2.-1.0.0", // negative minor, parses but doesn't meet >= 1
		"+2.1.0.0", // leading '+' is rejected by from_chars
	};

	for (char const* const version : malformed)
	{
		add_torrent_params const atp = sanitize_flags_fallback_for(p, version);
		TEST_CHECK(atp.sanitize_flags == path_sanitize_flags::libtorrent_2_0);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::deduplicate_full_path);
		TEST_CHECK(atp.sanitize_flags & path_sanitize_flags::case_insensitive_deduplication);
	}
}

TORRENT_TEST(sanitize_flags_version_boundary_cases)
{
	// the libtorrent_2_0 / libtorrent_2_1 split happens exactly at
	// version 2.1; verify the boundary and a few shapes of well-formed
	// version strings around it.

	add_torrent_params const p = generate_torrent();

	struct version_case
	{
		char const* version;
		path_sanitize_flags_t expected;
	};

	version_case const cases[] = {
		{"1.2.19.0", path_sanitize_flags::libtorrent_2_0}, // pre-2.0
		{"2.0.99.0", path_sanitize_flags::libtorrent_2_0}, // just below the boundary
		{"2.1", path_sanitize_flags::libtorrent_2_1}, // no tiny/revision component
		{"2.1.0.0", path_sanitize_flags::libtorrent_2_1}, // exactly at the boundary
		{"2.1.1.0-custom", path_sanitize_flags::libtorrent_2_1}, // trailing garbage after minor
		{"3.0.0.0", path_sanitize_flags::libtorrent_2_1}, // future major version
	};

	for (auto const& c : cases)
	{
		add_torrent_params const atp = sanitize_flags_fallback_for(p, c.version);
		TEST_CHECK(atp.sanitize_flags == c.expected);
	}
}

TORRENT_TEST(sanitize_flags_roundtrip)
{
	// an explicit sanitize_flags value survives a write/read resume data
	// round-trip.

	add_torrent_params p = generate_torrent();
	p.sanitize_flags = path_sanitize_flags::default_flags;

	std::vector<char> const resume_data = write_resume_data_buf(p);

	error_code ec;
	add_torrent_params atp = read_resume_data(resume_data, ec);
	TEST_CHECK(!ec);
	TEST_CHECK(atp.sanitize_flags == path_sanitize_flags::default_flags);
}

TORRENT_TEST(sanitize_flags_pinned_through_save_resume_data)
{
	// the sanitize_flags ruleset pinned on a live torrent at add-time must
	// be the value torrent::write_resume_data() actually reports, not the
	// add_torrent_params default. This exercises the real
	// torrent_handle::save_resume_data() path, as opposed to calling the
	// free write_resume_data_buf() function directly on a hand-built
	// add_torrent_params, which bypasses the torrent entirely.

	lt::load_torrent_limits cfg;
	cfg.sanitize_flags = lt::path_sanitize_flags_t{};
	lt::add_torrent_params p =
		lt::load_torrent_buffer(lt::write_torrent_file_buf(generate_torrent(), {}), cfg);
	p.save_path = ".";
	TEST_CHECK(p.sanitize_flags != lt::path_sanitize_flags::default_flags);

	lt::session ses(settings());
	lt::torrent_handle h = ses.add_torrent(p);

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(wait_for_alert(
		ses, save_resume_data_alert::alert_type, "sanitize_flags_pinned_through_save_resume_data"));

	TEST_CHECK(a);
	if (a == nullptr)
		return;

	TEST_CHECK(a->params.sanitize_flags == lt::path_sanitize_flags_t{});
}

#if TORRENT_ABI_VERSION < 4
namespace {
lt::path_sanitize_flags_t saved_sanitize_flags(lt::add_torrent_params p, char const* name)
{
	p.save_path = ".";
	lt::session ses(settings());
	lt::torrent_handle const h = ses.add_torrent(p);
	h.save_resume_data();
	auto const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type, name));
	TEST_CHECK(a);
	return a ? a->params.sanitize_flags : lt::path_sanitize_flags::all;
}
}

TORRENT_TEST(sanitize_flags_taken_from_torrent_info)
{
	// ti's file layout reflects the ruleset it was parsed with, so that's
	// what must be pinned, regardless of add_torrent_params::sanitize_flags
	lt::path_sanitize_flags_t const flags = lt::path_sanitize_flags::libtorrent_2_0;
	std::vector<char> const buf = lt::write_torrent_file_buf(generate_torrent(), {});
	lt::bdecode_node const e = lt::bdecode(buf);
	lt::error_code ec;
	lt::add_torrent_params p;
	p.ti = std::make_shared<lt::torrent_info>(e.dict_find_dict("info"),
		ec,
		lt::load_torrent_limits{.sanitize_flags = flags},
		lt::from_info_section);
	TEST_CHECK(!ec);
	TEST_CHECK(p.sanitize_flags != flags);
	TEST_CHECK(
		saved_sanitize_flags(std::move(p), "sanitize_flags_taken_from_torrent_info") == flags);
}

TORRENT_TEST(sanitize_flags_deprecated_torrent_info_ctor)
{
	std::vector<char> const buf = lt::write_torrent_file_buf(generate_torrent(), {});
	lt::add_torrent_params p;
	p.ti = std::make_shared<lt::torrent_info>(buf, lt::from_span);
	TEST_CHECK(saved_sanitize_flags(std::move(p), "sanitize_flags_deprecated_torrent_info_ctor")
		== lt::path_sanitize_flags::deprecated_default);
}
#endif

TORRENT_TEST(zero_file_prio)
{
	test_zero_file_prio();
}

TORRENT_TEST(mixing_file_and_piece_prio)
{
	test_zero_file_prio(false, true);
}

using test_mode_t = flags::bitfield_flag<std::uint8_t, struct test_mode_tag>;

namespace test_mode {
	constexpr test_mode_t file_prio = 0_bit;
	constexpr test_mode_t pieces_have = 1_bit;
	constexpr test_mode_t piece_prio = 2_bit;
	constexpr test_mode_t all_files_zero = 3_bit;
#if TORRENT_ABI_VERSION == 1
	constexpr test_mode_t deprecated = 4_bit;
#endif
	constexpr test_mode_t missing_files = 5_bit;
	constexpr test_mode_t pieces_have_all = 6_bit;
	constexpr test_mode_t missing_all_files = 7_bit;
	constexpr test_mode_t extended_files = 8_bit;
}

namespace {

void test_seed_mode(test_mode_t const flags)
{
	lt::session ses(settings());
	add_torrent_params p = generate_torrent(true);
	auto ti = p.ti;
	p.save_path = ".";

	if (flags & test_mode::missing_files)
	{
		TEST_CHECK(::remove(combine_path("test_resume", "tmp2").c_str()) == 0);
	}

	if (flags & test_mode::missing_all_files)
	{
		filesystem::remove_all("test_resume");
	}

	if (flags & test_mode::extended_files)
	{
		int const ret = ::truncate("test_resume" SEP "tmp2", 128 * 1024 + 10);
		TEST_EQUAL(ret, 0);
	}

	entry rd;

	rd["file-format"] = "libtorrent resume file";
	rd["file-version"] = 1;
	rd["info-hash"] = ti->info_hashes().v1.to_string();
	rd["blocks per piece"] = std::max(1, ti->piece_length() / 0x4000);

	if (flags & test_mode::file_prio)
	{
		// this should take it out of seed_mode
		entry::list_type& file_prio = rd["file_priority"].list();
		file_prio.push_back(entry(0));
		if (flags & test_mode::all_files_zero)
		{
			for (int i = 0; i < 100; ++i)
			{
				file_prio.push_back(entry(0));
			}
		}
	}

	if (flags & test_mode::pieces_have)
	{
		std::string pieces(std::size_t(ti->num_pieces()), '\x01');
		pieces[0] = '\0';
		rd["pieces"] = pieces;
	}

	if (flags & test_mode::pieces_have_all)
	{
		rd["pieces"] = std::string(std::size_t(ti->num_pieces()), '\x01');
	}

	if (flags & test_mode::piece_prio)
	{
		std::string pieces_prio(std::size_t(ti->num_pieces()), '\x01');
		pieces_prio[0] = '\0';
		rd["piece_priority"] = pieces_prio;
	}

	rd["seed_mode"] = 1;

	std::vector<char> const resume_data = bencode(rd);

#if TORRENT_ABI_VERSION == 1
	if (flags & test_mode::deprecated)
	{
		p.resume_data = resume_data;
	}
	else
#endif
	{
		error_code ec;
		p = read_resume_data(resume_data, ec);
		TEST_CHECK(!ec);
		p.ti = ti;
		p.save_path = ".";
	}

	torrent_handle h = ses.add_torrent(p);

	// if we have all pieces, any zero-priority file is not checked against the
	// disk. But if we have any zero-priority file, the seed-mode flag is cleared
	if ((flags & (test_mode::piece_prio
		| test_mode::missing_files
		| test_mode::missing_all_files
		| test_mode::pieces_have))
		|| (flags & (test_mode::pieces_have_all | test_mode::file_prio)) == test_mode::file_prio
		)
	{
		std::vector<alert*> alerts;
		bool done = false;
		auto const start_time = lt::clock_type::now();
		while (!done)
		{
			ses.wait_for_alert(seconds(1));
			ses.pop_alerts(&alerts);
			for (auto a : alerts)
			{
				std::printf("%s\n", a->message().c_str());
				if (auto const* sca = alert_cast<state_changed_alert>(a))
				{
					TEST_CHECK(sca->state != torrent_status::seeding);
					if (sca->state == torrent_status::downloading) done = true;
				}
				else if (alert_cast<torrent_finished_alert>(a))
				{
					// the torrent is not finished!
					TEST_CHECK(false);
				}
			}
			if (lt::clock_type::now() - start_time > seconds(5)) break;
		}
		TEST_CHECK(done);
		torrent_status const s = h.status();
		TEST_CHECK(!(s.flags & torrent_flags::seed_mode));
	}
	else
	{
		std::vector<alert*> alerts;
		bool done = false;
		bool finished = false;
		auto const start_time = lt::clock_type::now();
		while (!done || !finished)
		{
			ses.wait_for_alert(seconds(1));
			ses.pop_alerts(&alerts);
			for (auto a : alerts)
			{
				std::printf("%s\n", a->message().c_str());
				if (auto const* sca = alert_cast<state_changed_alert>(a))
				{
					TEST_CHECK(sca->state != torrent_status::checking_files);
					if (sca->state == torrent_status::seeding) done = true;
				}
				else if (alert_cast<torrent_finished_alert>(a))
				{
					finished = true;
				}
			}
			if (lt::clock_type::now() - start_time > seconds(5)) break;
		}
		TEST_CHECK(done);
		TEST_CHECK(finished);
		torrent_status const s = h.status();
		if (flags & test_mode::file_prio)
			TEST_CHECK(!(s.flags & torrent_flags::seed_mode));
		else
			TEST_CHECK(s.flags & torrent_flags::seed_mode);
	}
}

} // anonymous namespace

#if TORRENT_ABI_VERSION == 1
TORRENT_TEST(seed_mode_file_prio_deprecated)
{
	test_seed_mode(test_mode::file_prio | test_mode::deprecated);
}

TORRENT_TEST(seed_mode_piece_prio_deprecated)
{
	test_seed_mode(test_mode::pieces_have | test_mode::deprecated);
}

TORRENT_TEST(seed_mode_piece_have_deprecated)
{
	test_seed_mode(test_mode::piece_prio | test_mode::deprecated);
}

TORRENT_TEST(seed_mode_preserve_deprecated)
{
	test_seed_mode(test_mode::deprecated);
}

TORRENT_TEST(seed_mode_missing_files_deprecated)
{
	test_seed_mode(test_mode::missing_files | test_mode::deprecated);
}

TORRENT_TEST(seed_mode_missing_all_files_deprecated)
{
	test_seed_mode(test_mode::missing_all_files | test_mode::deprecated);
}

TORRENT_TEST(seed_mode_missing_files_with_pieces_deprecated)
{
	test_seed_mode(test_mode::missing_files | test_mode::pieces_have | test_mode::deprecated);
}

TORRENT_TEST(seed_mode_missing_files_with_all_pieces_deprecated)
{
	test_seed_mode(test_mode::missing_files | test_mode::pieces_have_all | test_mode::deprecated);
}
#endif

TORRENT_TEST(seed_mode_file_prio)
{
	test_seed_mode(test_mode::file_prio);
}

TORRENT_TEST(seed_mode_extended_files)
{
	test_seed_mode(test_mode::extended_files);
}

TORRENT_TEST(seed_mode_have_file_prio)
{
	test_seed_mode(test_mode::pieces_have_all | test_mode::file_prio);
}

TORRENT_TEST(seed_mode_piece_prio)
{
	test_seed_mode(test_mode::pieces_have);
}

TORRENT_TEST(seed_mode_piece_have)
{
	test_seed_mode(test_mode::piece_prio);
}

TORRENT_TEST(seed_mode_preserve)
{
	test_seed_mode(test_mode_t{});
}

TORRENT_TEST(seed_mode_missing_files)
{
	test_seed_mode(test_mode::missing_files);
}

TORRENT_TEST(seed_mode_missing_all_files)
{
	test_seed_mode(test_mode::missing_all_files);
}

TORRENT_TEST(seed_mode_missing_files_with_pieces)
{
	test_seed_mode(test_mode::missing_files | test_mode::pieces_have);
}

TORRENT_TEST(seed_mode_missing_files_with_all_pieces)
{
	test_seed_mode(test_mode::missing_files | test_mode::pieces_have_all);
}

TORRENT_TEST(seed_mode_load_peers)
{
	lt::session ses(settings());
	add_torrent_params p = generate_torrent();
	p.save_path = ".";
	p.flags |= torrent_flags::seed_mode;
	p.peers.push_back(tcp::endpoint(make_address("1.2.3.4"), 12345));

	torrent_handle h = ses.add_torrent(p);

	wait_for_alert(ses, torrent_checked_alert::alert_type, "seed_mode_load_peers");

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type
		, "seed_mode_load_peers"));

	TEST_CHECK(a);
	if (a == nullptr) return;

	auto const& peers = a->params.peers;
	TEST_EQUAL(peers.size(), 1);
	TEST_CHECK(peers[0] == tcp::endpoint(make_address("1.2.3.4"), 12345));
}

TORRENT_TEST(resume_save_load)
{
	lt::session ses(settings());
	torrent_handle h = test_resume_flags(ses, {}, "123", "");

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type
		, "resume_save_load"));

	TEST_CHECK(a);
	if (a == nullptr) return;

	auto const l = a->params.file_priorities;

	TEST_EQUAL(l.size(), 3);
	TEST_EQUAL(l[0], 1_pri);
	TEST_EQUAL(l[1], 2_pri);
	TEST_EQUAL(l[2], 3_pri);
}

TORRENT_TEST(resume_scrape_data)
{
	lt::session ses(settings());
	torrent_handle h = test_resume_flags(ses, {}, "", "");

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type, "resume_scrape_data"));

	TEST_CHECK(a);
	if (a == nullptr)
		return;

	TEST_EQUAL(a->params.num_complete, 1354);
	TEST_EQUAL(a->params.num_incomplete, 1355);
	TEST_EQUAL(a->params.num_downloaded, 1356);
}

TORRENT_TEST(resume_scrape_data_unknown)
{
	lt::session ses(settings());
	add_torrent_params p = generate_torrent();
	p.save_path = ".";
	torrent_handle h = ses.add_torrent(p);

	torrent_status const s = h.status();
	TEST_EQUAL(s.num_complete, -1);
	TEST_EQUAL(s.num_incomplete, -1);

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type, "resume_scrape_data_unknown"));

	TEST_CHECK(a);
	if (a == nullptr)
		return;

	TEST_EQUAL(a->params.num_complete, -1);
	TEST_EQUAL(a->params.num_incomplete, -1);
	TEST_EQUAL(a->params.num_downloaded, -1);

	// the unknown sentinel must be encoded as -1 in the resume file
	std::vector<char> const resume_data = write_resume_data_buf(a->params);
	error_code ec;
	bdecode_node const rd = bdecode(resume_data, ec);
	TEST_CHECK(!ec);
	TEST_EQUAL(rd.dict_find_int_value("num_complete", 0), -1);
	TEST_EQUAL(rd.dict_find_int_value("num_incomplete", 0), -1);
	TEST_EQUAL(rd.dict_find_int_value("num_downloaded", 0), -1);
}

TORRENT_TEST(resume_save_load_resume)
{
	lt::session ses(settings());
	torrent_handle h = test_resume_flags(ses, {}, "", "123");

	h.save_resume_data();

	save_resume_data_alert const* a = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type
		, "resume_save_load"));

	TEST_CHECK(a);
	if (a == nullptr) return;

	auto const l = a->params.file_priorities;

	TEST_EQUAL(l.size(), 3);
	TEST_EQUAL(l[0], 1_pri);
	TEST_EQUAL(l[1], 2_pri);
	TEST_EQUAL(l[2], 3_pri);
}

TORRENT_TEST(file_priorities_resume)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "", "123").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 1_pri);
	TEST_EQUAL(file_priorities[1], 2_pri);
	TEST_EQUAL(file_priorities[2], 3_pri);
}

TORRENT_TEST(file_priorities1)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "010").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 0_pri);
	TEST_EQUAL(file_priorities[1], 1_pri);
	TEST_EQUAL(file_priorities[2], 0_pri);

//#error save resume data and assert the file priorities are preserved
}

TORRENT_TEST(file_priorities2)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "123").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 1_pri);
	TEST_EQUAL(file_priorities[1], 2_pri);
	TEST_EQUAL(file_priorities[2], 3_pri);
}

TORRENT_TEST(file_priorities3)
{
	lt::session ses(settings());
	std::vector<download_priority_t> file_priorities = test_resume_flags(ses, {}, "4321").get_file_priorities();

	TEST_EQUAL(file_priorities.size(), 3);
	TEST_EQUAL(file_priorities[0], 4_pri);
	TEST_EQUAL(file_priorities[1], 3_pri);
	TEST_EQUAL(file_priorities[2], 2_pri);
}

TORRENT_TEST(plain)
{
	lt::session ses(settings());

	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags_t{});
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

TORRENT_TEST(seed_mode)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::seed_mode).status();
	default_tests(s, now);
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::seed_mode);
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

TORRENT_TEST(seed_mode_no_verify_files)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::seed_mode | torrent_flags::no_verify_files).status();
	default_tests(s, now);
	// note that torrent_flags::no_verify_files is NOT set here
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::seed_mode);
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

TORRENT_TEST(upload_mode)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses, torrent_flags::upload_mode).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::upload_mode);
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

#ifndef TORRENT_DISABLE_SHARE_MODE
TORRENT_TEST(share_mode)
{
	lt::session ses(settings());
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses
		, torrent_flags::share_mode).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::share_mode);
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}
#endif

TORRENT_TEST(auto_managed)
{
	lt::session ses(settings());
	// resume data overrides the auto-managed flag
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses, torrent_flags::auto_managed).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	// auto managed torrents may have been paused by the time we get here, so
	// filter out that flag
	TEST_EQUAL((s.flags & flags_mask) & ~torrent_flags::paused, torrent_flags::auto_managed);
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);
}

TORRENT_TEST(paused)
{
	lt::session ses(settings());
	// resume data overrides the paused flag
	auto const now = lt::clock_type::now();
	torrent_status s = test_resume_flags(ses, torrent_flags::paused).status();
	default_tests(s, now);
#ifdef TORRENT_WINDOWS
	TEST_EQUAL(s.save_path, "c:\\add_torrent_params save_path");
#else
	TEST_EQUAL(s.save_path, "/add_torrent_params save_path");
#endif
	TEST_EQUAL(s.flags & flags_mask, torrent_flags::paused);
	TEST_EQUAL(s.connections_limit, 1345);
	TEST_EQUAL(s.uploads_limit, 1346);

	// TODO: test all other resume flags here too. This would require returning
	// more than just the torrent_status from test_resume_flags. Also http seeds
	// and trackers for instance
}

TORRENT_TEST(no_metadata)
{
	lt::session ses(settings());

	add_torrent_params p;
	p.info_hashes.v1 = sha1_hash("abababababababababab");
	p.save_path = ".";
	p.name = "foobar";
	torrent_handle h = ses.add_torrent(p);
	h.save_resume_data(torrent_handle::save_info_dict);
	alert const* a = wait_for_alert(ses, save_resume_data_alert::alert_type);
	TEST_CHECK(a);
	save_resume_data_alert const* ra = alert_cast<save_resume_data_alert>(a);
	TEST_CHECK(ra);
	if (ra)
	{
		auto const& atp = ra->params;
		TEST_EQUAL(atp.info_hashes, p.info_hashes);
		TEST_EQUAL(atp.name, "foobar");
	}
}

template <typename Fun>
void test_unfinished_pieces(Fun f)
{
	// create a torrent and complete files
	add_torrent_params p = generate_torrent(true, true);
	auto ti = p.ti;
	p.have_pieces.resize(ti->num_pieces(), true);
	p.save_path = ".";

	f(*ti, p);

	lt::session ses(settings());
	torrent_handle h = ses.add_torrent(p);
	torrent_status s = h.status();
	TEST_EQUAL(s.info_hashes, ti->info_hashes());

	if (s.state == torrent_status::seeding) return;

	print_alerts(ses, "ses");

	for (int i = 0; i < 30; ++i)
	{
		std::this_thread::sleep_for(lt::milliseconds(100));
		s = h.status();
		print_alerts(ses, "ses");
		if (s.state == torrent_status::seeding) return;
	}

	TEST_EQUAL(s.state, torrent_status::seeding);
}

TORRENT_TEST(unfinished_pieces_pure_seed)
{
	test_unfinished_pieces([](torrent_info const&, add_torrent_params&){});
}

TORRENT_TEST(unfinished_pieces_check_all)
{
	test_unfinished_pieces([](torrent_info const&, add_torrent_params& atp)
	{
		atp.have_pieces.clear();
	});
}

TORRENT_TEST(unfinished_pieces_finished)
{
	// make sure that a piece that isn't marked as "have", but whose blocks are
	// all downloaded gets checked and turn into "have".
	test_unfinished_pieces([](torrent_info const& ti, add_torrent_params& atp)
	{
		atp.have_pieces.clear_bit(0_piece);
		atp.unfinished_pieces[0_piece].resize(ti.piece_length() / 0x4000, true);
	});
}

TORRENT_TEST(unfinished_pieces_all_finished)
{
	// make sure that a piece that isn't marked as "have", but whose blocks are
	// all downloaded gets checked and turn into "have".
	test_unfinished_pieces([](torrent_info const& ti, add_torrent_params& atp)
	{
		// we have none of the pieces
		atp.have_pieces.clear_all();
		int const blocks_per_piece = ti.piece_length() / 0x4000;

		// but all pieces are downloaded
		for (piece_index_t p : ti.piece_range())
			atp.unfinished_pieces[p].resize(blocks_per_piece, true);
	});
}

TORRENT_TEST(unfinished_pieces_resume_check)
{
	// resume data saved in the middle of a check, with complete unfinished
	// pieces past the point the check got to. The resumed check hashes those
	// pieces, so they must not also be verified individually, which would
	// issue two hash jobs for the same piece
	test_unfinished_pieces([](torrent_info const& ti, add_torrent_params& atp) {
		atp.have_pieces.resize(1);
		int const blocks_per_piece = ti.piece_length() / 0x4000;
		for (piece_index_t p = 1_piece; p < ti.end_piece(); ++p)
			atp.unfinished_pieces[p].resize(blocks_per_piece, true);
	});
}

TORRENT_TEST(unfinished_pieces_resume_check_partial)
{
	// resume data saved in the middle of a check, with a partial unfinished
	// piece past the point the check got to. The check fails that piece, but
	// its finished blocks must survive
	add_torrent_params p = generate_torrent(true, false);
	p.save_path = ".";
	p.flags &= ~torrent_flags::paused;
	p.flags &= ~torrent_flags::auto_managed;
	p.have_pieces.resize(1, false);
	int const blocks_per_piece = p.ti->piece_length() / 0x4000;
	TEST_CHECK(blocks_per_piece > 3);
	bitfield partial(blocks_per_piece, false);
	partial.set_bit(0);
	partial.set_bit(2);
	p.unfinished_pieces[2_piece] = partial;

	lt::session ses(settings());
	torrent_handle h = ses.add_torrent(p);
	TEST_CHECK(wait_for_alert(ses, torrent_checked_alert::alert_type, "ses"));

	h.save_resume_data();
	auto const* rs = alert_cast<save_resume_data_alert>(
		wait_for_alert(ses, save_resume_data_alert::alert_type, "ses"));
	TEST_CHECK(rs != nullptr);
	if (rs == nullptr)
		return;

	auto const& up = rs->params.unfinished_pieces;
	TEST_EQUAL(up.size(), 1);
	auto const it = up.find(2_piece);
	TEST_CHECK(it != up.end());
	if (it == up.end())
		return;
	TEST_EQUAL(it->second.count(), 2);
	TEST_CHECK(it->second.get_bit(0));
	TEST_CHECK(it->second.get_bit(2));
}

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
// this test relies on (and tests) the disk I/O being asynchronous. Since the
// posix_disk_io isn't, this test won't pass
TORRENT_TEST(resume_data_have_pieces)
{
	if (sizeof(void*) < 8)
	{
		// disable this test when disk I/O is not async
		return;
	}

	std::vector<lt::create_file_entry> fs;
	fs.emplace_back("tmp1", 128 * 1024 * 8);
	lt::create_torrent t(std::move(fs), 128 * 1024);

	TEST_CHECK(t.num_pieces() > 0);

	std::vector<char> piece_data(std::size_t(t.piece_length()), 0);
	aux::random_bytes(piece_data);

	sha1_hash const ph = lt::hasher(piece_data).final();
	for (auto const i : t.piece_range())
		t.set_hash(i, ph);

	std::vector<char> const buf = bencode(t.generate());
	lt::add_torrent_params atp = load_torrent_buffer(buf);

	lt::session ses(settings());
	atp.flags &= ~torrent_flags::paused;
	atp.save_path = ".";
	auto h = ses.add_torrent(atp);
	wait_for_downloading(ses, "");
	h.add_piece(0_piece, std::move(piece_data));

	h.save_resume_data();
	ses.pause();

	auto const* rs = static_cast<save_resume_data_alert const*>(
		wait_for_alert(ses, save_resume_data_alert::alert_type));
	TEST_CHECK(rs != nullptr);
	if (rs == nullptr)
		return;

	// the disk threads may or may not have written the piece by the time the
	// resume data is generated. We only have the piece once it's been written,
	// until then it must be saved as unfinished
	auto const& have = rs->params.have_pieces;
	bool const written = !have.empty() && have.get_bit(0_piece);
	TEST_EQUAL(rs->params.unfinished_pieces.size(), written ? 0u : 1u);
}
#endif

namespace {

std::map<file_index_t, std::string> saved_renamed_files(add_torrent_params p)
{
	lt::session ses(settings());
	p.save_path = ".";
	torrent_handle const h = ses.add_torrent(std::move(p));
	h.save_resume_data(torrent_handle::save_info_dict);
	auto const* ra =
		alert_cast<save_resume_data_alert>(wait_for_alert(ses, save_resume_data_alert::alert_type));
	TEST_CHECK(ra);
	if (!ra)
		return {};

	// this is what write_resume_data() saves as "mapped_files"
	return ra->params.renamed_files;
}

// the torrent_info has no duplicate filenames resolved
add_torrent_params unresolved_duplicate_filenames()
{
	add_torrent_params const resolved = make_torrent(
		{{"dup/foo.txt", 1024}, {"dup/foo.txt", 1024}}, 16 * 1024, lt::create_torrent::v1_only);
	auto const info = resolved.ti->info_section();
	error_code ec;
	add_torrent_params p;
	// full-path deduplication resolves duplicates as renamed files, rather
	// than renamed path elements
	load_torrent_limits cfg;
	cfg.sanitize_flags = path_sanitize_flags::libtorrent_2_1;
	p.sanitize_flags = cfg.sanitize_flags;
	p.ti = std::make_shared<torrent_info>(bdecode(info), ec, cfg, from_info_section);
	TEST_CHECK(!ec);
	return p;
}

} // anonymous namespace

TORRENT_TEST(resume_duplicate_filenames_unresolved)
{
	auto const renamed = saved_renamed_files(unresolved_duplicate_filenames());
	TEST_CHECK(renamed
		== (std::map<file_index_t, std::string>{{1_file, combine_path("dup", "foo.1.txt")}}));
}

TORRENT_TEST(resume_duplicate_filenames_unresolved_override)
{
	// an explicit rename in add_torrent_params takes precedence over the
	// resolved name
	add_torrent_params p = unresolved_duplicate_filenames();
	p.renamed_files[1_file] = combine_path("dup", "bar.txt");
	auto const renamed = saved_renamed_files(std::move(p));
	TEST_CHECK(
		renamed == (std::map<file_index_t, std::string>{{1_file, combine_path("dup", "bar.txt")}}));
}

#if TORRENT_ABI_VERSION < 4
TORRENT_TEST(resume_torrent_info_renamed_file)
{
	// a rename in the torrent_info, without it in
	// add_torrent_params::renamed_files
	add_torrent_params p = make_torrent(
		{{"dir/foo.txt", 1024}, {"dir/bar.txt", 1024}}, 16 * 1024, lt::create_torrent::v1_only);
	p.ti->rename_file(1_file, combine_path("dir", "renamed.txt"));
	auto const renamed = saved_renamed_files(std::move(p));
	TEST_CHECK(renamed
		== (std::map<file_index_t, std::string>{{1_file, combine_path("dir", "renamed.txt")}}));
}

TORRENT_TEST(resume_torrent_info_renamed_file_override)
{
	// an explicit rename in add_torrent_params takes precedence over the
	// rename in the torrent_info
	add_torrent_params p = make_torrent(
		{{"dir/foo.txt", 1024}, {"dir/bar.txt", 1024}}, 16 * 1024, lt::create_torrent::v1_only);
	p.ti->rename_file(1_file, combine_path("dir", "renamed.txt"));
	p.renamed_files[1_file] = combine_path("dir", "user.txt");
	auto const renamed = saved_renamed_files(std::move(p));
	TEST_CHECK(renamed
		== (std::map<file_index_t, std::string>{{1_file, combine_path("dir", "user.txt")}}));
}

TORRENT_TEST(resume_torrent_info_remap_files)
{
	// remapping to a different number of files is not a rename
	add_torrent_params p = make_torrent({{"dir/a", 1024}, {"dir/b", 1024}, {"dir/c", 1024}},
		16 * 1024,
		lt::create_torrent::v1_only);
	file_storage remapped;
	remapped.add_file(combine_path("dir", "all"), 3 * 1024);
	p.ti->remap_files(remapped);
	TEST_CHECK(saved_renamed_files(std::move(p)).empty());
}

TORRENT_TEST(resume_torrent_info_remap_files_same_count)
{
	// remapping to the same number of files, but with different boundaries,
	// is not a rename
	add_torrent_params p = make_torrent(
		{{"dir/a", 1024}, {"dir/b", 512}, {"dir/c", 512}}, 16 * 1024, lt::create_torrent::v1_only);
	file_storage remapped;
	remapped.add_file(combine_path("dir", "x"), 512);
	remapped.add_file(combine_path("dir", "y"), 512);
	remapped.add_file(combine_path("dir", "z"), 1024);
	p.ti->remap_files(remapped);
	TEST_CHECK(saved_renamed_files(std::move(p)).empty());
}

TORRENT_TEST(resume_torrent_info_remap_files_duplicate_filenames)
{
	// resolving the duplicate filenames of the remapped files would yield
	// renames that don't apply to the original layout
	add_torrent_params p = make_torrent(
		{{"dir/a", 1024}, {"dir/b", 512}, {"dir/c", 512}}, 16 * 1024, lt::create_torrent::v1_only);
	file_storage remapped;
	remapped.add_file(combine_path("dup", "foo.txt"), 512);
	remapped.add_file(combine_path("dup", "foo.txt"), 512);
	remapped.add_file(combine_path("dup", "bar.txt"), 1024);
	p.ti->remap_files(remapped);
	TEST_CHECK(saved_renamed_files(std::move(p)).empty());
}
#endif

// See https://github.com/arvidn/libtorrent/issues/5174
TORRENT_TEST(removed)
{
	lt::session ses(settings());
	add_torrent_params p = generate_torrent();
	p.save_path = ".";
	// we're _likely_ to trigger the condition, but not guaranteed. loop
	// until we do.
	bool triggered = false;
	for (int i = 0; i < 10; i++) {
		torrent_handle h = ses.add_torrent(p);
		// this is asynchronous
		ses.remove_torrent(h);
		try {
			h.save_resume_data();
			triggered = true;
		} catch (std::exception const&) {
			std::printf("failed to trigger condition, retrying\n");
		}
	}
	TEST_CHECK(triggered);
	if (!triggered) return;
	alert const* a = wait_for_alert(ses, save_resume_data_failed_alert::alert_type);
	TEST_CHECK(a != nullptr);
}

#if TORRENT_ABI_VERSION == 1
namespace {
// adds a torrent through the deprecated add_torrent_params::resume_data
// field, with resume data saved from a torrent with resume_flags
torrent_flags_t legacy_resume_flags(
	torrent_flags_t const resume_flags, torrent_flags_t const atp_flags)
{
	lt::session ses(settings());
	add_torrent_params saved = generate_torrent();
	saved.info_hashes = saved.ti->info_hashes();
	saved.save_path = ".";
	saved.flags = resume_flags;

	add_torrent_params p;
	p.ti = saved.ti;
	p.save_path = ".";
	p.flags = atp_flags;
	p.resume_data = write_resume_data_buf(saved);
	return ses.add_torrent(std::move(p)).flags();
}

torrent_flags_t const network_flags =
	torrent_flags::allow_i2p_peers | torrent_flags::allow_clearnet_peers;
} // anonymous namespace

TORRENT_TEST(legacy_resume_network_flags)
{
	// resume data wins
	TEST_CHECK((legacy_resume_flags(torrent_flags::allow_i2p_peers, {}) & network_flags)
		== torrent_flags::allow_i2p_peers);
	TEST_CHECK(
		(legacy_resume_flags(torrent_flags::allow_i2p_peers, torrent_flags::allow_clearnet_peers)
			& network_flags)
		== torrent_flags::allow_i2p_peers);
	TEST_CHECK((legacy_resume_flags(network_flags, {}) & network_flags) == network_flags);
}

TORRENT_TEST(legacy_resume_network_flags_automatic)
{
	// resume data in automatic mode keeps the caller's policy
	TEST_CHECK((legacy_resume_flags({}, torrent_flags::allow_i2p_peers) & network_flags)
		== torrent_flags::allow_i2p_peers);
	TEST_CHECK((legacy_resume_flags({}, {}) & network_flags) == torrent_flags_t{});
}

TORRENT_TEST(legacy_resume_network_flags_override)
{
	TEST_CHECK((legacy_resume_flags(torrent_flags::allow_clearnet_peers,
					torrent_flags::allow_i2p_peers | add_torrent_params::flag_override_resume_data)
				   & network_flags)
		== torrent_flags::allow_i2p_peers);
}

#if TORRENT_USE_I2P
TORRENT_TEST(legacy_resume_i2p_torrent)
{
	TEST_CHECK(legacy_resume_flags(torrent_flags::i2p_torrent, {}) & torrent_flags::i2p_torrent);
	TEST_CHECK(legacy_resume_flags(
				   torrent_flags::i2p_torrent, add_torrent_params::flag_override_resume_data)
		& torrent_flags::i2p_torrent);
}
#endif
#endif
