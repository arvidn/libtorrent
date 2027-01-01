/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#include "test.hpp"

#if TORRENT_USE_RTC

#include "libtorrent/session.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/aux_/torrent.hpp"
#include "libtorrent/aux_/peer_connection.hpp"
#include "libtorrent/aux_/session_impl.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/hex.hpp"

#include "setup_transfer.hpp"
#include "settings.hpp"
#include "test_utils.hpp"

#include <fstream>
#include <future>
#include <optional>

using namespace lt;
using namespace std::chrono_literals;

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

// the protocol_v2 state of each of the torrent's connections
static std::vector<bool> connection_protocols(lt::session& ses, torrent_handle const& th)
{
	std::promise<std::vector<bool>> result;
	post_torrent(ses, th, [&result](aux::torrent& t) {
		std::vector<bool> ret;
		for (aux::peer_connection const* pc : t)
			ret.push_back(pc->protocol_v2());
		result.set_value(std::move(ret));
	});
	return result.get_future().get();
}

// Stands in for a WebTorrent tracker: relays a single SDP offer/answer pair
// directly between the two torrents' rtc_signaling objects, in-process,
// with no signaling server involved. This exercises the full rtc_signaling
// / rtc_stream / peer_connection / piece-picker path exactly the way a real
// WebSocket tracker relay would, minus the wire protocol itself (which is
// covered separately by the websocket_tracker_connection parsing tests).
// info_hash is the one the offer and answer are relayed under, a tracker
// keeps the two swarms of a hybrid torrent apart.
// offer_aborted means tor1 is expected to be paused before its offer is
// gathered, which aborts the offer batch
static void connect_rtc_peers(lt::session& ses1,
	torrent_handle const& tor1,
	lt::session& ses2,
	torrent_handle const& tor2,
	sha1_hash const& info_hash,
	bool const offer_aborted = false)
{
	using aux::request_callback;
	using aux::rtc_answer;
	using aux::rtc_offer;

	// on_rtc_offer() drops offers unless the receiving torrent already has
	// its own rtc_signaling object, so make sure tor2 has one before we hand
	// it tor1's offer. The offer this generates is never used.
	post_torrent(ses2, tor2, [info_hash](aux::torrent& t2) {
		static_cast<request_callback&>(t2).generate_rtc_offers(
			1, info_hash, [](error_code const&, std::vector<rtc_offer> const&) {});
	});

	post_torrent(
		ses1, tor1, [&ses1, &ses2, tor1, tor2, info_hash, offer_aborted](aux::torrent& t1) {
			static_cast<request_callback&>(t1).generate_rtc_offers(1,
				info_hash,
				[&ses1, &ses2, tor1, tor2, info_hash, offer_aborted](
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
					offer.answer_callback = [&ses1, tor1](
												peer_id const&, rtc_answer const& answer) {
						post_torrent(ses1, tor1, [answer](aux::torrent& t1b) {
							static_cast<request_callback&>(t1b).on_rtc_answer(answer);
						});
					};

					post_torrent(ses2, tor2, [offer, info_hash](aux::torrent& t2) {
						static_cast<request_callback&>(t2).on_rtc_offer(info_hash, offer);
					});
				});
		});
}

enum class torrent_kind
{
	v1_only,
	hybrid,
	v2_only,
};

static create_flags_t create_flags(torrent_kind const kind)
{
	switch (kind)
	{
		case torrent_kind::v1_only:
			return create_torrent::v1_only;
		case torrent_kind::hybrid:
			return {};
		case torrent_kind::v2_only:
			return create_torrent::v2_only;
	}
	return {};
}

// a magnet link with only one of a hybrid torrent's info hashes makes the
// downloader a member of just that swarm, like a peer that doesn't support
// the other protocol version
enum class downloader_knows
{
	metadata,
	magnet_both,
	magnet_v1,
	magnet_v2,
	// a btih magnet carrying the truncated v2 info hash, parse_magnet_uri()
	// stores it as the v1 hash
	magnet_truncated_v2,
};

enum class offerer
{
	seeder,
	downloader,
};

// the only swarm both peers are in, if there is just one
static std::optional<protocol_version> common_protocol(
	torrent_kind const kind, downloader_knows const knows)
{
	if (kind == torrent_kind::v1_only || knows == downloader_knows::magnet_v1)
		return protocol_version::V1;
	if (kind == torrent_kind::v2_only || knows == downloader_knows::magnet_v2
		|| knows == downloader_knows::magnet_truncated_v2)
		return protocol_version::V2;
	return std::nullopt;
}

// hybrid_protocol picks the swarm when both peers know both info hashes
static void test_webtorrent_transfer(torrent_kind const kind,
	downloader_knows const knows,
	offerer const offers = offerer::seeder,
	std::optional<protocol_version> const hybrid_protocol = std::nullopt)
{
	auto const common = common_protocol(kind, knows);
	TEST_CHECK(!common || !hybrid_protocol);
	protocol_version const protocol =
		common ? *common : hybrid_protocol.value_or(protocol_version::V1);

	std::string const suffix = "_webtorrent_" + std::to_string(static_cast<int>(kind)) + "_"
		+ std::to_string(static_cast<int>(knows)) + "_" + std::to_string(static_cast<int>(protocol))
		+ "_" + std::to_string(static_cast<int>(offers));

	error_code ec;
	remove_all("tmp1" + suffix, ec);
	remove_all("tmp2" + suffix, ec);

	// declared before the sessions so they're destructed last, letting the
	// sessions shut down in parallel
	session_proxy p1;
	session_proxy p2;

	settings_pack pack = settings();
	// the connection must outlive the transfer, to check what it negotiated
	pack.set_bool(settings_pack::close_redundant_connections, false);
	session_params const sp(pack);
	lt::session ses1(sp);
	lt::session ses2(sp);

	int const piece_size = 16 * 1024;

	create_directory("tmp1" + suffix, ec);
	std::ofstream file(combine_path("tmp1" + suffix, "temporary"));
	add_torrent_params atp =
		::create_torrent(&file, "temporary", piece_size, 9, false, create_flags(kind));
	file.close();

	atp.flags &= ~torrent_flags::paused;
	atp.flags &= ~torrent_flags::auto_managed;

	// not setup_transfer(), it gives a magnet downloader both info hashes.
	// No tracker is configured and settings() disables DHT/LSD/uPnP/NAT-PMP,
	// so the sessions can only find each other through connect_rtc_peers()
	add_torrent_params seed = atp;
	seed.save_path = "tmp1" + suffix;
	seed.flags |= torrent_flags::seed_mode;
	torrent_handle const tor1 = ses1.add_torrent(seed);

	add_torrent_params dl = atp;
	dl.save_path = "tmp2" + suffix;
	if (knows != downloader_knows::metadata)
	{
		dl.info_hashes = atp.ti->info_hashes();
		dl.ti.reset();
		dl.merkle_trees.clear();
		if (knows == downloader_knows::magnet_v1)
			dl.info_hashes.v2.clear();
		else if (knows == downloader_knows::magnet_v2)
			dl.info_hashes.v1.clear();
		else if (knows == downloader_knows::magnet_truncated_v2)
			dl.info_hashes = info_hash_t(dl.info_hashes.get(protocol_version::V2));
	}
	torrent_handle const tor2 = ses2.add_torrent(dl);

	// connect before waiting on anything, a magnet downloader only reaches the
	// downloading state once this peer has sent it the metadata
	sha1_hash const swarm_hash = atp.ti->info_hashes().get(protocol);
	if (offers == offerer::seeder)
		connect_rtc_peers(ses1, tor1, ses2, tor2, swarm_hash);
	else
		connect_rtc_peers(ses2, tor2, ses1, tor1, swarm_hash);

	int rtc_connects = 0;
#ifndef TORRENT_DISABLE_LOGGING
	// hybrid peers agree on either hash, so the transfer alone doesn't show
	// that a peer in the v2 swarm would get the hash it knows
	std::string const expected_handshake = "ih: " + aux::to_hex(swarm_hash);
	int handshakes = 0;
#endif
	auto const check_alert = [&](alert const* a) {
		if (auto const* pc = alert_cast<peer_connect_alert>(a))
		{
			TEST_CHECK(pc->socket_type == socket_type_t::rtc);
			++rtc_connects;
		}
#ifndef TORRENT_DISABLE_LOGGING
		if (auto const* pl = alert_cast<peer_log_alert>(a))
		{
			if (pl->event_type == peer_log_alert::handshake
				&& pl->direction == peer_log_alert::outgoing_message)
			{
				TEST_EQUAL(pl->log_message(), expected_handshake);
				++handshakes;
			}
		}
#endif
		return false;
	};

	auto const start_time = lt::clock_type::now();
	while (lt::clock_type::now() - start_time < 30s)
	{
		ses2.wait_for_alert(200ms);

		print_alerts(ses1, "ses1", false, false, check_alert);
		print_alerts(ses2, "ses2", false, false, check_alert);

		if (tor2.status().is_seeding) break;
	}

	// the transfer may complete while the alerts popped in the last iteration
	// are printed. Both peer_connect_alerts are posted before any payload is
	// sent, so they are queued by now
	print_alerts(ses1, "ses1", false, false, check_alert);
	print_alerts(ses2, "ses2", false, false, check_alert);

	TEST_CHECK(tor2.status().is_seeding);
	// one peer_connect_alert from each session's point of view
	TEST_EQUAL(rtc_connects, 2);
#ifndef TORRENT_DISABLE_LOGGING
	TEST_EQUAL(handshakes, 2);
#endif

	// a single-hash magnet must learn the other hash from the metadata
	TEST_CHECK(tor2.info_hashes() == atp.ti->info_hashes());

	// a v2 file verifies once all its blocks are in even without hash
	// requests, so a transfer in the wrong protocol still completes
	for (auto const& [ses, tor] : {std::pair<lt::session&, torrent_handle const&>{ses1, tor1},
			 std::pair<lt::session&, torrent_handle const&>{ses2, tor2}})
	{
		auto const protocols = connection_protocols(ses, tor);
		TEST_EQUAL(protocols.size(), 1);
		for (bool const v2 : protocols)
			TEST_EQUAL(v2, protocol == protocol_version::V2);
	}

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
	remove_all("tmp1" + suffix, ec);
	remove_all("tmp2" + suffix, ec);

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
		setup_transfer(&ses1, &ses2, nullptr, true, false, false, suffix, piece_size, &atp);

	ip_filter filter;
	filter.add_rule(
		make_address_v4("0.0.0.0"), make_address_v4("255.255.255.255"), ip_filter::blocked);
	filter.add_rule(make_address_v6("::"),
		make_address_v6("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"),
		ip_filter::blocked);
	lt::session& filtered = filter_offerer ? ses1 : ses2;
	lt::torrent_handle const& filtered_tor = filter_offerer ? tor1 : tor2;
	filtered.set_ip_filter(filter);

	connect_rtc_peers(ses1, tor1, ses2, tor2, atp.ti->info_hashes().v1);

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
	remove_all("tmp1" + suffix, ec);
	remove_all("tmp2" + suffix, ec);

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
		setup_transfer(&ses1, &ses2, nullptr, true, false, false, suffix, piece_size, &atp);

	connect_rtc_peers(ses1, tor1, ses2, tor2, atp.ti->info_hashes().v1, !pause_answerer);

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

TORRENT_TEST(webtorrent_transfer_v1)
{
	test_webtorrent_transfer(torrent_kind::v1_only, downloader_knows::metadata);
}

TORRENT_TEST(webtorrent_transfer_v1_magnet)
{
	test_webtorrent_transfer(torrent_kind::v1_only, downloader_knows::magnet_v1);
}

TORRENT_TEST(webtorrent_transfer)
{
	test_webtorrent_transfer(torrent_kind::hybrid, downloader_knows::metadata);
}

TORRENT_TEST(webtorrent_transfer_hybrid_v2_swarm)
{
	test_webtorrent_transfer(
		torrent_kind::hybrid, downloader_knows::metadata, offerer::seeder, protocol_version::V2);
}

TORRENT_TEST(webtorrent_transfer_metadata)
{
	test_webtorrent_transfer(torrent_kind::hybrid, downloader_knows::magnet_both);
}

TORRENT_TEST(webtorrent_transfer_metadata_v2_swarm)
{
	test_webtorrent_transfer(
		torrent_kind::hybrid, downloader_knows::magnet_both, offerer::seeder, protocol_version::V2);
}

TORRENT_TEST(webtorrent_transfer_hybrid_magnet_v1)
{
	test_webtorrent_transfer(torrent_kind::hybrid, downloader_knows::magnet_v1);
}

TORRENT_TEST(webtorrent_transfer_hybrid_magnet_v2)
{
	test_webtorrent_transfer(torrent_kind::hybrid, downloader_knows::magnet_v2);
}

TORRENT_TEST(webtorrent_transfer_hybrid_magnet_v2_downloader_offers)
{
	test_webtorrent_transfer(
		torrent_kind::hybrid, downloader_knows::magnet_v2, offerer::downloader);
}

TORRENT_TEST(webtorrent_transfer_hybrid_magnet_truncated_v2)
{
	test_webtorrent_transfer(torrent_kind::hybrid, downloader_knows::magnet_truncated_v2);
}

TORRENT_TEST(webtorrent_transfer_hybrid_magnet_truncated_v2_downloader_offers)
{
	test_webtorrent_transfer(
		torrent_kind::hybrid, downloader_knows::magnet_truncated_v2, offerer::downloader);
}

TORRENT_TEST(webtorrent_transfer_v2)
{
	test_webtorrent_transfer(torrent_kind::v2_only, downloader_knows::metadata);
}

TORRENT_TEST(webtorrent_transfer_v2_magnet)
{
	test_webtorrent_transfer(torrent_kind::v2_only, downloader_knows::magnet_v2);
}

TORRENT_TEST(webtorrent_transfer_v2_magnet_downloader_offers)
{
	test_webtorrent_transfer(
		torrent_kind::v2_only, downloader_knows::magnet_v2, offerer::downloader);
}

TORRENT_TEST(webtorrent_transfer_v2_magnet_truncated_v2)
{
	test_webtorrent_transfer(torrent_kind::v2_only, downloader_knows::magnet_truncated_v2);
}

TORRENT_TEST(webtorrent_transfer_v2_magnet_truncated_v2_downloader_offers)
{
	test_webtorrent_transfer(
		torrent_kind::v2_only, downloader_knows::magnet_truncated_v2, offerer::downloader);
}

TORRENT_TEST(webtorrent_ip_filter_offerer) { test_webtorrent_ip_filter(true); }

TORRENT_TEST(webtorrent_ip_filter_answerer) { test_webtorrent_ip_filter(false); }

TORRENT_TEST(webtorrent_paused_answerer) { test_webtorrent_paused(true); }

TORRENT_TEST(webtorrent_paused_offerer) { test_webtorrent_paused(false); }

#else

TORRENT_TEST(disabled) {}

#endif // TORRENT_USE_RTC
