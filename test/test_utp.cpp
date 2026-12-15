/*

Copyright (c) 2010, 2012-2021, Arvid Norberg
Copyright (c) 2016-2018, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <filesystem>
#include "libtorrent/session.hpp"
#include "libtorrent/session_settings.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/time.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/utp_stream.hpp"
#include "libtorrent/aux_/utp_socket_manager.hpp"
#include "libtorrent/aux_/session_settings.hpp"
#include "libtorrent/performance_counters.hpp"
#include <tuple>
#include <functional>
#include <vector>

#include "test.hpp"
#include "setup_transfer.hpp"
#include "settings.hpp"
#include "test_utils.hpp"
#include <fstream>

#ifdef TORRENT_UTP_LOG_ENABLE
#include "libtorrent/utp_stream.hpp"
#endif

using namespace lt;
namespace filesystem = std::filesystem;

namespace {

void test_transfer()
{
#ifdef TORRENT_UTP_LOG_ENABLE
	lt::set_utp_stream_logging(true);
#endif

	// in case the previous run was terminated
	error_code ec;
	filesystem::remove_all("tmp1_utp");
	filesystem::remove_all("tmp2_utp");

	// these are declared before the session objects
	// so that they are destructed last. This enables
	// the sessions to destruct in parallel
	session_proxy p1;
	session_proxy p2;

	settings_pack pack = settings();
	pack.set_bool(settings_pack::enable_lsd, false);
	pack.set_bool(settings_pack::enable_natpmp, false);
	pack.set_bool(settings_pack::enable_upnp, false);
	pack.set_bool(settings_pack::enable_dht, false);
	pack.set_int(settings_pack::out_enc_policy, settings_pack::pe_disabled);
	pack.set_int(settings_pack::in_enc_policy, settings_pack::pe_disabled);
	pack.set_bool(settings_pack::enable_outgoing_tcp, false);
	pack.set_bool(settings_pack::enable_incoming_tcp, false);
	pack.set_bool(settings_pack::announce_to_all_trackers, true);
	pack.set_bool(settings_pack::announce_to_all_tiers, true);
	pack.set_bool(settings_pack::prefer_udp_trackers, false);
	pack.set_int(settings_pack::min_reconnect_time, 1);
	pack.set_str(settings_pack::listen_interfaces, test_listen_interface());
	lt::session ses1(pack);

	pack.set_str(settings_pack::listen_interfaces, test_listen_interface());
	lt::session ses2(pack);

	torrent_handle tor1;
	torrent_handle tor2;

	ec.clear();
	create_directory("tmp1_utp", ec);
	if (ec)
	{
		std::printf("ERROR: failed to create test directory \"tmp1_utp\": (%d) %s\n"
			, ec.value(), ec.message().c_str());
	}
	std::ofstream file("tmp1_utp/temporary");
	add_torrent_params atp = ::create_torrent(&file, "temporary", 128 * 1024, 6, false);
	file.close();

	// for performance testing
	atp.flags &= ~torrent_flags::paused;
	atp.flags &= ~torrent_flags::auto_managed;
//	atp.storage = &disabled_storage_constructor;

	// test using piece sizes smaller than 16kB
	std::tie(tor1, tor2, std::ignore) =
		setup_transfer(&ses1, &ses2, nullptr, setup_flags::connect, "_utp", 0, &atp);

	const int timeout = 16;

	auto const start_time = lt::clock_type::now();
	for (int i = 0; i < timeout; ++i)
	{
		print_alerts(ses1, "ses1", true, true);
		print_alerts(ses2, "ses2", true, true);

		std::this_thread::sleep_for(lt::milliseconds(500));

		torrent_status st1 = tor1.status();
		torrent_status st2 = tor2.status();

		print_ses_rate(start_time, &st1, &st2);

		if (st2.is_finished) break;

		TEST_CHECK(st1.state == torrent_status::seeding
			|| st1.state == torrent_status::checking_files);
		TEST_CHECK(st2.state == torrent_status::downloading);
	}

	TEST_CHECK(tor1.status().is_finished);
	TEST_CHECK(tor2.status().is_finished);

	// this allows shutting down the sessions in parallel
	p1 = ses1.abort();
	p2 = ses2.abort();
}

} // anonymous namespace

TORRENT_TEST(utp)
{
	test_transfer();

	filesystem::remove_all("tmp1_utp");
	filesystem::remove_all("tmp2_utp");
}

TORRENT_TEST(compare_less_wrap)
{
	using lt::aux::compare_less_wrap;

	TEST_CHECK(compare_less_wrap(1, 2, 0xffff));
	TEST_CHECK(!compare_less_wrap(2, 1, 0xffff));
	TEST_CHECK(compare_less_wrap(100, 200, 0xffff));
	TEST_CHECK(!compare_less_wrap(200, 100, 0xffff));
	TEST_CHECK(compare_less_wrap(0xfff0, 0x000f, 0xffff)); // wrap
	TEST_CHECK(!compare_less_wrap(0xfff0, 0xff00, 0xffff));
}

namespace {

// drives the passive (accepting) side of a uTP handshake with hand-crafted
// packets, capturing everything it sends
struct utp_responder
{
	io_context ios;
	aux::session_settings sett;
	counters cnt;
	std::vector<std::vector<char>> sent;
	aux::utp_socket_manager sm{
		[this](std::weak_ptr<aux::utp_socket_interface>,
			udp::endpoint const&,
			span<char const> p,
			error_code&,
			aux::udp_send_flags_t) { sent.emplace_back(p.begin(), p.end()); },
		[this](aux::socket_type s) { accepted.push_back(std::move(s)); },
		ios,
		sett,
		cnt,
		nullptr};
	std::vector<aux::socket_type> accepted;
	udp::endpoint const ep{make_address_v4("10.0.0.1"), 6881};

	// the remote end's clock is frozen at this time
	static constexpr std::uint32_t peer_time = 1;

	// echoed in timestamp_difference_microseconds. Like a well behaved peer,
	// this is updated from every packet we receive, but tests may override it
	std::uint32_t reply_micro = 0;

	// returns the packets sent in response
	std::vector<std::vector<char>> incoming(int const type,
		std::uint16_t const conn_id,
		std::uint16_t const seq_nr,
		std::uint16_t const ack_nr)
	{
		std::vector<char> buf(sizeof(aux::utp_header) + (type == aux::ST_DATA ? 4 : 0), 'x');
		auto* h = reinterpret_cast<aux::utp_header*>(buf.data());
		h->type_ver = std::uint8_t((type << 4) | 1);
		h->extension = 0;
		h->connection_id = conn_id;
		h->timestamp_microseconds = peer_time;
		h->timestamp_difference_microseconds = reply_micro;
		h->wnd_size = 0x100000;
		h->seq_nr = seq_nr;
		h->ack_nr = ack_nr;
		sent.clear();
		sm.incoming_packet({}, ep, buf);
		sm.socket_drained();
		if (!sent.empty())
			reply_micro = peer_time
				- reinterpret_cast<aux::utp_header const*>(sent.back().data())
					  ->timestamp_microseconds;
		return std::move(sent);
	}
};

aux::utp_header const& header(std::vector<char> const& p)
{
	return *reinterpret_cast<aux::utp_header const*>(p.data());
}

} // anonymous namespace

TORRENT_TEST(utp_unconfirmed_requires_exact_ack)
{
	utp_responder r;
	std::uint16_t const conn_id = 1000;
	std::uint16_t const syn_seq = 0xfffe;

	auto const syn_ack = r.incoming(aux::ST_SYN, conn_id, syn_seq, 0);
	TEST_EQUAL(syn_ack.size(), 1);
	TEST_EQUAL(r.accepted.size(), 1);
	if (syn_ack.size() != 1)
		return;
	TEST_EQUAL(header(syn_ack[0]).get_type(), aux::ST_STATE);
	TEST_EQUAL(int(header(syn_ack[0]).ack_nr), int(syn_seq));
	std::uint16_t const ack = std::uint16_t(header(syn_ack[0]).seq_nr - 1);
	std::uint16_t const data_conn_id = conn_id + 1;

	// stale ACKs, which are tolerated on established connections, must not
	// count as proof that the remote end received our SYN-ACK
	for (int i = 1; i <= 3; ++i)
	{
		auto const resp = r.incoming(
			aux::ST_DATA, data_conn_id, std::uint16_t(syn_seq + 1), std::uint16_t(ack - i));
		TEST_CHECK(resp.empty());
	}
	TEST_CHECK(
		r.incoming(aux::ST_DATA, data_conn_id, std::uint16_t(syn_seq + 1), std::uint16_t(ack + 1))
			.empty());

	auto const resp = r.incoming(aux::ST_DATA, data_conn_id, std::uint16_t(syn_seq + 1), ack);
	TEST_EQUAL(resp.size(), 1);
	if (resp.size() == 1)
	{
		TEST_EQUAL(header(resp[0]).get_type(), aux::ST_STATE);
		TEST_EQUAL(int(header(resp[0]).ack_nr), int(std::uint16_t(syn_seq + 1)));
	}

	// once confirmed, stale ACKs are accepted again
	auto const resp2 =
		r.incoming(aux::ST_DATA, data_conn_id, std::uint16_t(syn_seq + 2), std::uint16_t(ack - 3));
	TEST_EQUAL(resp2.size(), 1);
	if (resp2.size() == 1)
		TEST_EQUAL(int(header(resp2[0]).ack_nr), int(std::uint16_t(syn_seq + 2)));
}

TORRENT_TEST(utp_unconfirmed_requires_timestamp_echo)
{
	utp_responder r;
	std::uint16_t const syn_seq = 100;

	// expected ack_nr, or -1
	auto const syn = [&](std::uint16_t const conn_id) {
		auto const syn_ack = r.incoming(aux::ST_SYN, conn_id, syn_seq, 0);
		TEST_EQUAL(syn_ack.size(), 1);
		if (syn_ack.size() != 1)
			return -1;
		return header(syn_ack[0]).seq_nr - 1;
	};

	auto const data = [&](std::uint16_t const conn_id, int const ack) {
		return int(r.incoming(aux::ST_DATA,
						std::uint16_t(conn_id + 1),
						std::uint16_t(syn_seq + 1),
						std::uint16_t(ack))
					   .size());
	};

	// offsets to the correct echo, in microseconds. Positive means a larger
	// round-trip time
	std::vector<std::tuple<std::int64_t, bool>> const cases = {
		{0, true},
		{2'000'000, true},
		{-50'000, true},
		{-200'000, false},
		{6'000'000, false},
		{1'000'000'000, false},
		{-1'000'000'000, false},
	};

	std::uint16_t conn_id = 1000;
	for (auto const& [offset, valid] : cases)
	{
		conn_id += 2;
		int const ack = syn(conn_id);
		if (ack < 0)
			continue;
		std::uint32_t const correct = r.reply_micro;
		r.reply_micro = std::uint32_t(correct + std::uint32_t(offset));
		TEST_EQUAL(data(conn_id, ack), valid ? 1 : 0);
		if (!valid)
		{
			// a failed echo doesn't abandon the connection
			r.reply_micro = correct;
			TEST_EQUAL(data(conn_id, ack), 1);
		}
	}

	// a peer that hasn't received anything from us has no sample to echo
	conn_id += 2;
	int const ack = syn(conn_id);
	if (ack < 0)
		return;
	std::uint32_t const correct = r.reply_micro;
	r.reply_micro = 0;
	TEST_EQUAL(data(conn_id, ack), 0);
	r.reply_micro = correct;
	TEST_EQUAL(data(conn_id, ack), 1);

	// the echo is only checked until the connection is confirmed
	r.reply_micro = 0;
	TEST_EQUAL(r.incoming(aux::ST_DATA,
					std::uint16_t(conn_id + 1),
					std::uint16_t(syn_seq + 2),
					std::uint16_t(ack))
				   .size(),
		1);
	TEST_EQUAL(int(r.accepted.size()), int(cases.size()) + 1);
}
