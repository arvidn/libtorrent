/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <filesystem>
#include "libtorrent/config.hpp"

#include "test.hpp"

#if TORRENT_USE_RTC

#include "libtorrent/session.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/aux_/torrent.hpp"
#include "libtorrent/aux_/session_impl.hpp"
#include "libtorrent/aux_/path.hpp"

#include "setup_transfer.hpp"
#include "settings.hpp"
#include "test_utils.hpp"

#include <fstream>

using namespace lt;
using namespace std::chrono_literals;
namespace filesystem = std::filesystem;

// posts "fun" onto ses's network thread and runs it against the torrent's
// internal object. Mirrors post_torrent() in test_fast_extension.cpp.
// native_handle() is only safe to touch from libtorrent's own thread.
template <typename Fun>
static void post_torrent(lt::session& ses, torrent_handle const& th, Fun fun)
{
	auto const tor = th.native_handle();
	TEST_CHECK(tor);
	if (!tor) return;
	post(ses.native_handle()->get_context(), [tor, fun] { fun(*tor); });
}

// Stands in for a WebTorrent tracker: relays a single SDP offer/answer pair
// directly between the two torrents' rtc_signaling objects, in-process,
// with no signaling server involved. This exercises the full rtc_signaling
// / rtc_stream / peer_connection / piece-picker path exactly the way a real
// WebSocket tracker relay would, minus the wire protocol itself (which is
// covered separately by the websocket_tracker_connection parsing tests).
// offer_aborted means tor1 is expected to be paused before its offer is
// gathered, which aborts the offer batch
static void connect_rtc_peers(lt::session& ses1,
	torrent_handle const& tor1,
	lt::session& ses2,
	torrent_handle const& tor2,
	bool const offer_aborted = false)
{
	using aux::request_callback;
	using aux::rtc_answer;
	using aux::rtc_offer;

	// on_rtc_offer() drops offers unless the receiving torrent already has
	// its own rtc_signaling object, so make sure tor2 has one before we hand
	// it tor1's offer. The offer this generates is never used.
	post_torrent(ses2, tor2, [](aux::torrent& t2) {
		static_cast<request_callback&>(t2).generate_rtc_offers(
			1, [](error_code const&, std::vector<rtc_offer> const&) {});
	});

	post_torrent(ses1, tor1, [&ses1, &ses2, tor1, tor2, offer_aborted](aux::torrent& t1) {
		static_cast<request_callback&>(t1).generate_rtc_offers(1,
			[&ses1, &ses2, tor1, tor2, offer_aborted](
				error_code const& ec, std::vector<rtc_offer> const& offers) {
				if (offer_aborted)
				{
					TEST_EQUAL(ec, error_code(boost::asio::error::operation_aborted));
					TEST_CHECK(offers.empty());
					return;
				}
				TEST_CHECK(!ec);
				TEST_CHECK(!offers.empty());
				if (ec || offers.empty())
					return;

				rtc_offer offer = offers[0];
				offer.answer_callback = [&ses1, tor1](peer_id const&, rtc_answer const& answer) {
					post_torrent(ses1, tor1, [answer](aux::torrent& t1b) {
						static_cast<request_callback&>(t1b).on_rtc_answer(answer);
					});
				};

				post_torrent(ses2, tor2, [offer](aux::torrent& t2) {
					static_cast<request_callback&>(t2).on_rtc_offer(offer);
				});
			});
	});
}

// use_metadata_transfer sets the setup_flags::use_metadata_transfer bit in
// the flags passed to setup_transfer(): false gives tor2 the full
// torrent_info up front, true adds it as a magnet (info hash only),
// requiring the ut_metadata extension to fetch it over the same WebRTC
// connection before the piece transfer can start.
static void test_webtorrent_transfer(bool const use_metadata_transfer)
{
	std::string const suffix = use_metadata_transfer ? "_webtorrent_metadata" : "_webtorrent";

	error_code ec;
	filesystem::remove_all("tmp1" + suffix);
	filesystem::remove_all("tmp2" + suffix);

	// declared before the sessions so they're destructed last, letting the
	// sessions shut down in parallel
	session_proxy p1;
	session_proxy p2;

	settings_pack pack = settings();
	session_params sp(pack);
	lt::session ses1(sp);
	lt::session ses2(sp);

	int const piece_size = 16 * 1024;

	create_directory("tmp1" + suffix, ec);
	std::ofstream file(combine_path("tmp1" + suffix, "temporary"));
	add_torrent_params atp = ::create_torrent(&file, "temporary", piece_size, 9, false);
	file.close();

	atp.flags &= ~torrent_flags::paused;
	atp.flags &= ~torrent_flags::auto_managed;

	torrent_handle tor1;
	torrent_handle tor2;
	setup_flags_t flags = {};
	if (use_metadata_transfer)
		flags |= setup_flags::use_metadata_transfer;
	std::tie(tor1, tor2, std::ignore) =
		setup_transfer(&ses1, &ses2, nullptr, flags, suffix, piece_size, &atp);

	// connect the two torrents over WebRTC instead of TCP/uTP, using an
	// in-process stand-in for the tracker's signaling relay. This has to
	// happen before waiting on anything else: with use_metadata_transfer,
	// tor2 has no metadata yet and can only reach the "downloading" state
	// once a peer (the one we're about to connect) has supplied it.
	connect_rtc_peers(ses1, tor1, ses2, tor2);

	// setup_transfer() never calls connect_peer(), no tracker is configured
	// (create_torrent's add_tracker is false), and settings() disables
	// DHT/LSD/uPnP/NAT-PMP, so the two sessions have no way to learn about
	// each other except through connect_rtc_peers() above. That rules out a
	// TCP/uTP connection by construction, but verify it positively too: every
	// peer_connect_alert must report socket_type_t::rtc.
	int rtc_connects = 0;
	auto const check_socket_type = [&](alert const* a) {
		if (auto const* pc = alert_cast<peer_connect_alert>(a))
		{
			TEST_CHECK(pc->socket_type == socket_type_t::rtc);
			++rtc_connects;
		}
		return false;
	};

	auto const start_time = lt::clock_type::now();
	while (lt::clock_type::now() - start_time < 30s)
	{
		ses2.wait_for_alert(200ms);

		print_alerts(ses1, "ses1", false, false, check_socket_type);
		print_alerts(ses2, "ses2", false, false, check_socket_type);

		if (tor2.status().is_seeding) break;
	}

	// the transfer may complete while the alerts popped in the last iteration
	// are printed. Both peer_connect_alerts are posted before any payload is
	// sent, so they are queued by now
	print_alerts(ses1, "ses1", false, false, check_socket_type);
	print_alerts(ses2, "ses2", false, false, check_socket_type);

	TEST_CHECK(tor2.status().is_seeding);
	// one peer_connect_alert from each session's point of view
	TEST_CHECK(rtc_connects == 2);

	p1 = ses1.abort();
	p2 = ses2.abort();
}

// a peer connected over WebRTC must be subject to the IP filter, just like
// TCP and uTP peers. filter_offerer selects which side has the filter: the
// one that generated the offer (and receives the answer), or the one that
// receives the offer (and generates the answer).
static void test_webtorrent_ip_filter(bool const filter_offerer)
{
	std::string const suffix = filter_offerer ? "_webtorrent_filter1" : "_webtorrent_filter2";

	error_code ec;
	filesystem::remove_all("tmp1" + suffix);
	filesystem::remove_all("tmp2" + suffix);

	session_proxy p1;
	session_proxy p2;

	settings_pack const pack = settings();
	session_params const sp(pack);
	lt::session ses1(sp);
	lt::session ses2(sp);

	int const piece_size = 16 * 1024;

	create_directory("tmp1" + suffix, ec);
	std::ofstream file(combine_path("tmp1" + suffix, "temporary"));
	add_torrent_params atp = ::create_torrent(&file, "temporary", piece_size, 9, false);
	file.close();

	atp.flags &= ~torrent_flags::paused;
	atp.flags &= ~torrent_flags::auto_managed;

	torrent_handle tor1;
	torrent_handle tor2;
	std::tie(tor1, tor2, std::ignore) =
		setup_transfer(&ses1, &ses2, nullptr, setup_flags_t{}, suffix, piece_size, &atp);

	ip_filter filter;
	filter.add_rule(
		make_address_v4("0.0.0.0"), make_address_v4("255.255.255.255"), ip_filter::blocked);
	filter.add_rule(make_address_v6("::"),
		make_address_v6("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"),
		ip_filter::blocked);
	lt::session& filtered = filter_offerer ? ses1 : ses2;
	lt::torrent_handle const& filtered_tor = filter_offerer ? tor1 : tor2;
	filtered.set_ip_filter(filter);

	connect_rtc_peers(ses1, tor1, ses2, tor2);

	// track each session's peer_blocked_alert separately, to make sure it's
	// the session with the filter that blocks the peer
	bool blocked1 = false;
	bool blocked2 = false;
	auto const check_blocked = [](bool& flag) {
		return [&flag](alert const* a) {
			if (auto const* pb = alert_cast<peer_blocked_alert>(a))
			{
				if (pb->reason == peer_blocked_alert::ip_filter)
					flag = true;
			}
			return false;
		};
	};
	bool const& blocked = filter_offerer ? blocked1 : blocked2;
	bool const& unfiltered_blocked = filter_offerer ? blocked2 : blocked1;

	auto const start_time = lt::clock_type::now();
	while (lt::clock_type::now() - start_time < 10s)
	{
		ses2.wait_for_alert(200ms);

		print_alerts(ses1, "ses1", false, false, check_blocked(blocked1));
		print_alerts(ses2, "ses2", false, false, check_blocked(blocked2));

		if (blocked || tor2.status().is_seeding)
			break;
	}

	TEST_CHECK(blocked);
	TEST_CHECK(!unfiltered_blocked);
	TEST_CHECK(!tor2.status().is_seeding);
	TEST_CHECK(filtered_tor.status().num_peers == 0);

	p1 = ses1.abort();
	p2 = ses2.abort();
}

// a paused torrent must not take WebRTC peers. pause_answerer selects
// whether tor2 refuses the offer, or tor1's pending offer is aborted
static void test_webtorrent_paused(bool const pause_answerer)
{
	std::string const suffix = pause_answerer ? "_webtorrent_paused1" : "_webtorrent_paused2";

	error_code ec;
	filesystem::remove_all("tmp1" + suffix);
	filesystem::remove_all("tmp2" + suffix);

	session_proxy p1;
	session_proxy p2;

	settings_pack const pack = settings();
	session_params const sp(pack);
	lt::session ses1(sp);
	lt::session ses2(sp);

	int const piece_size = 16 * 1024;

	create_directory("tmp1" + suffix, ec);
	std::ofstream file(combine_path("tmp1" + suffix, "temporary"));
	add_torrent_params atp = ::create_torrent(&file, "temporary", piece_size, 9, false);
	file.close();

	atp.flags &= ~torrent_flags::paused;
	atp.flags &= ~torrent_flags::auto_managed;

	torrent_handle tor1;
	torrent_handle tor2;
	std::tie(tor1, tor2, std::ignore) =
		setup_transfer(&ses1, &ses2, nullptr, setup_flags_t{}, suffix, piece_size, &atp);

	connect_rtc_peers(ses1, tor1, ses2, tor2, !pause_answerer);

	// queued on the network thread behind generate_rtc_offers(), and ahead
	// of the offer and answer, which wait for ICE gathering
	torrent_handle const& paused_tor = pause_answerer ? tor2 : tor1;
	paused_tor.pause();

	int rtc_connects = 0;
	auto const check_connect = [&](alert const* a) {
		if (alert_cast<peer_connect_alert>(a))
			++rtc_connects;
		return false;
	};

	auto const start_time = lt::clock_type::now();
	while (lt::clock_type::now() - start_time < 5s)
	{
		ses2.wait_for_alert(200ms);

		print_alerts(ses1, "ses1", false, false, check_connect);
		print_alerts(ses2, "ses2", false, false, check_connect);

		if (rtc_connects > 0 || tor2.status().is_seeding)
			break;
	}

	TEST_EQUAL(rtc_connects, 0);
	TEST_CHECK(!tor2.status().is_seeding);
	TEST_EQUAL(paused_tor.status().num_peers, 0);

	p1 = ses1.abort();
	p2 = ses2.abort();
}

TORRENT_TEST(webtorrent_transfer) { test_webtorrent_transfer(false); }

TORRENT_TEST(webtorrent_transfer_metadata) { test_webtorrent_transfer(true); }

TORRENT_TEST(webtorrent_ip_filter_offerer) { test_webtorrent_ip_filter(true); }

TORRENT_TEST(webtorrent_ip_filter_answerer) { test_webtorrent_ip_filter(false); }

TORRENT_TEST(webtorrent_paused_answerer) { test_webtorrent_paused(true); }

TORRENT_TEST(webtorrent_paused_offerer) { test_webtorrent_paused(false); }

#else

TORRENT_TEST(disabled) {}

#endif // TORRENT_USE_RTC
