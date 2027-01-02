/*

Copyright (c) 2020, Alden Torres
Copyright (c) 2020-2021, Arvid Norberg
Copyright (c) 2020, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"
#include <libtorrent/aux_/torrent.hpp>
#include <libtorrent/magnet_uri.hpp>

#include "test.hpp"
#include "test_utils.hpp"
#include "setup_transfer.hpp"
#include "settings.hpp"
#include "session_mock.hpp"

#if TORRENT_USE_RTC

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <rtc/rtc.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <boost/asio.hpp>

#include <iostream>
#include <chrono>
#include <numeric>
#include <algorithm>
#include <random>

#include <cstdio>
#include <cstdarg>

using namespace std::placeholders;
using namespace std::chrono_literals;
using namespace lt;

using aux::rtc_signaling;
using aux::rtc_stream;
using aux::rtc_stream_init;
using aux::rtc_offer;
using aux::rtc_answer;

namespace {

// rtc_signaling only carries it through to the stream handler
sha1_hash const offer_info_hash("abcdefghijklmnopqrst");

void test_parse_endpoint() {
	error_code ec;
	rtc_stream::endpoint_type endpoint;

	endpoint = aux::rtc_parse_endpoint("10.9.8.7:65432", ec);
	TEST_CHECK(!ec);
	TEST_EQUAL(endpoint.address().to_string(), "10.9.8.7");
	TEST_EQUAL(endpoint.port(), 65432);
	ec.clear();

	endpoint = aux::rtc_parse_endpoint("2001:0db8:85a3::8a2e:370:7334:1234", ec);
	TEST_CHECK(!ec);
	TEST_EQUAL(endpoint.address().to_string(), "2001:db8:85a3::8a2e:370:7334");
	TEST_EQUAL(endpoint.port(), 1234);
	ec.clear();

	endpoint = aux::rtc_parse_endpoint("10.9.8.7", ec);
	TEST_EQUAL(ec, errors::parse_failed);
	ec.clear();

	endpoint = aux::rtc_parse_endpoint("invalid:6666", ec);
	TEST_CHECK(ec);
}

// shared across all tests in this file (rather than one per test) because
// libdatachannel's background thread pool is process-global and doesn't
// synchronously stop when a test's connections are closed; a late completion
// posted from those threads to a per-test io_context that has since been
// destroyed would be a dangling reference. With a process-lifetime
// io_context that's always safe, at the cost of stale completions from one
// test occasionally being serviced while a later test is running (made
// harmless by the weak_ptr checks in rtc_signaling's callbacks).
boost::asio::io_context io_context;
bool success = false;

void run_test() {
	success = false;

	std::chrono::seconds const duration = 30s;
	auto const begin_time = clock_type::now();
	auto const end_time = begin_time + duration;
	do {
		// restart() requires stopped() == true; outstanding per-connection
		// timers mean that isn't always the case, so check rather than
		// calling it unconditionally
		if (io_context.stopped()) io_context.restart();
		io_context.run_one_until(end_time);
	}
	while (!success && clock_type::now() < end_time);

	if(!success)
		std::cout << "Test timed out after " << duration.count() << " seconds" << std::endl;

	TEST_CHECK(success == true);
}

// formatting a torrent alert from this thread posts the release of a
// strong torrent reference to io_context. Run those while the
// session_mock the torrent refers to still exists
void drain()
{
	io_context.restart();
	io_context.poll();
}

// a socket of an unspecified listen_interfaces entry, which WebTorrent
// doesn't bind to
void add_unbound_listen_socket(session_mock& ses)
{
	ses.add_listen_socket(make_address("127.0.0.1"), aux::listen_socket_t::expanded_unspecified);
}

void test_offers()
{
	time_point const start_time = clock_type::now();

	session_mock ses(io_context);
	add_unbound_listen_socket(ses);
	auto const tor = std::make_shared<aux::torrent>(ses,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	std::shared_ptr<rtc_signaling> sig;

	int const requested_offers_count = 10;

	auto offers_handler = [&](error_code const& ec, std::vector<rtc_offer> offers) {
		TEST_CHECK(!ec);

		std::cout << "Generated " << int(offers.size()) << " offers" << std::endl;
		TEST_EQUAL(int(offers.size()), requested_offers_count);

		std::cout << "Test succeeded" << std::endl;
		success = true;
	};

	auto handler = [&](rtc_stream_init, sha1_hash const&) {};

	sig = std::make_shared<rtc_signaling>(io_context, tor, handler);

	std::cout << "Generating " << requested_offers_count << " offers" << std::endl;
	sig->generate_offers(requested_offers_count, offer_info_hash, offers_handler);

	run_test();

	ses.print_alerts(start_time);

	sig->close();
	drain();
}

std::vector<std::string> host_candidates(rtc_offer const& offer)
{
	std::vector<std::string> ret;
	for (rtc::Candidate c : rtc::Description(offer.sdp, "offer").candidates())
	{
		if (c.type() != rtc::Candidate::Type::Host)
			continue;
		TEST_CHECK(c.resolve());
		std::cout << "host candidate: " << c.address().value_or("") << std::endl;
		ret.push_back(c.address().value_or(""));
	}
	return ret;
}

// the host candidates of a single offer from a session with the specified
// listen socket
std::vector<std::string> offer_candidates(
	address const& listen_addr, aux::listen_socket_flags_t const flags)
{
	session_mock ses(io_context);
	ses.add_listen_socket(listen_addr, flags);
	auto const tor = std::make_shared<aux::torrent>(ses,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	std::vector<std::string> ret;
	auto const offers_handler = [&](error_code const& ec, std::vector<rtc_offer> offers) {
		TEST_CHECK(!ec);
		TEST_EQUAL(int(offers.size()), 1);
		if (!offers.empty())
			ret = host_candidates(offers[0]);
		success = true;
	};

	auto const sig =
		std::make_shared<rtc_signaling>(io_context, tor, [](rtc_stream_init, sha1_hash const&) {});
	sig->generate_offers(1, offer_info_hash, offers_handler);
	run_test();
	sig->close();
	drain();
	return ret;
}

void test_listen_socket_selection()
{
	session_mock ses(io_context);
	TEST_CHECK(!aux::webtorrent_listen_socket(ses));

	auto const ssl = ses.add_listen_socket(make_address("10.0.0.1"));
	ssl->ssl = aux::transport::ssl;
	TEST_CHECK(!aux::webtorrent_listen_socket(ses));

	auto const local =
		ses.add_listen_socket(make_address("10.0.0.2"), aux::listen_socket_t::local_network);
	TEST_CHECK(aux::webtorrent_listen_socket(ses) == aux::listen_socket_handle(local));

	// explicit IPs aren't flagged local_network, unless the "l" suffix is used
	ses.add_listen_socket(make_address("127.0.0.1"));
	ses.add_listen_socket(make_address("fe80::1"));
	ses.add_listen_socket(make_address("169.254.1.1"));
	TEST_CHECK(aux::webtorrent_listen_socket(ses) == aux::listen_socket_handle(local));

	auto const global = ses.add_listen_socket(make_address("10.0.0.3"));
	ses.add_listen_socket(make_address("10.0.0.4"));
	TEST_CHECK(aux::webtorrent_listen_socket(ses) == aux::listen_socket_handle(global));
}

void test_bind_address()
{
	session_mock ses(io_context);
	TEST_CHECK(aux::webtorrent_bind_address({}).is_unspecified());

	auto const s = ses.add_listen_socket(make_address("10.0.0.1"));
	TEST_EQUAL(aux::webtorrent_bind_address(s), make_address("10.0.0.1"));

	// expanded from a device name
	s->flags |= aux::listen_socket_t::was_expanded;
	s->device = "tun0";
	TEST_EQUAL(aux::webtorrent_bind_address(s), make_address("10.0.0.1"));

	// one of the sockets of a wildcard listen_interfaces entry, which have
	// the device name filled in too
	s->flags |= aux::listen_socket_t::expanded_unspecified;
	s->device = "eth0";
	TEST_CHECK(aux::webtorrent_bind_address(s).is_unspecified());
}

void test_bound_offer_candidates()
{
	// bound to the listen address, the agent advertises only that address,
	// even a loopback one
	std::vector<std::string> const bound = offer_candidates(make_address("127.0.0.1"), {});
	TEST_CHECK(bound == std::vector<std::string>{"127.0.0.1"});

	// unbound, the agent advertises the addresses of all interfaces, except
	// loopback
	std::vector<std::string> const unbound =
		offer_candidates(make_address("127.0.0.1"), aux::listen_socket_t::expanded_unspecified);
	TEST_CHECK(std::find(unbound.begin(), unbound.end(), "127.0.0.1") == unbound.end());
}

void test_no_listen_socket()
{
	session_mock ses1(io_context);
	add_unbound_listen_socket(ses1);
	auto const tor1 = std::make_shared<aux::torrent>(ses1,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	// as if the listen address went away, e.g. with a VPN interface
	session_mock ses2(io_context);
	auto const tor2 = std::make_shared<aux::torrent>(ses2,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	auto const sig1 =
		std::make_shared<rtc_signaling>(io_context, tor1, [](rtc_stream_init, sha1_hash const&) {});
	auto const sig2 =
		std::make_shared<rtc_signaling>(io_context, tor2, [](rtc_stream_init, sha1_hash const&) {});

	error_code offers_ec;
	sig2->generate_offers(
		1, offer_info_hash, [&](error_code const& ec, std::vector<rtc_offer> offers) {
			offers_ec = ec;
			TEST_CHECK(offers.empty());
		});
	TEST_EQUAL(offers_ec,
		boost::system::errc::make_error_code(boost::system::errc::address_not_available));

	bool answered = false;
	sig1->generate_offers(
		1, offer_info_hash, [&](error_code const& ec, std::vector<rtc_offer> offers) {
			TEST_CHECK(!ec);
			success = true;
			if (offers.empty())
				return;
			rtc_offer offer = offers[0];
			offer.answer_callback = [&](peer_id const&, rtc_answer const&) { answered = true; };
			sig2->process_offer(offer, offer_info_hash);
		});
	run_test();

	// answers are generated asynchronously
	auto const end_time = clock_type::now() + 2s;
	while (!answered && clock_type::now() < end_time)
	{
		if (io_context.stopped())
			io_context.restart();
		io_context.run_one_until(end_time);
	}
	TEST_CHECK(!answered);

	sig1->close();
	sig2->close();
	drain();
}

void test_connectivity(std::optional<address> const& listen_addr = std::nullopt)
{
	time_point const start_time = clock_type::now();

	session_mock ses1(io_context);
	if (listen_addr)
		ses1.add_listen_socket(*listen_addr);
	else
		add_unbound_listen_socket(ses1);
	auto const tor1 = std::make_shared<aux::torrent>(ses1,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	session_mock ses2(io_context);
	if (listen_addr)
		ses2.add_listen_socket(*listen_addr);
	else
		add_unbound_listen_socket(ses2);
	auto const tor2 = std::make_shared<aux::torrent>(ses2,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	std::shared_ptr<rtc_signaling> sig1, sig2;
	rtc_stream_init init1, init2;
	bool endpoint1_connected = false;
	bool endpoint2_connected = false;

	auto answer_callback = [&](peer_id const&, rtc_answer const& answer) {
		std::cout << "Signaling 2: Generated an answer" << std::endl;

		std::cout << "Signaling 1: Processing the answer" << std::endl;
		sig1->process_answer(answer);
	};

	auto offers_handler = [&](error_code const& ec, std::vector<rtc_offer> offers) {
		TEST_CHECK(!ec);

		std::cout << "Signaling 1: Generated " << int(offers.size()) << " offer(s)" << std::endl;
		TEST_EQUAL(int(offers.size()), 1);
		if (offers.empty()) return;

		rtc_offer offer = offers[0];
		offer.answer_callback = answer_callback;

		std::cout << "Signaling 2: Processing the offer" << std::endl;
		sig2->process_offer(offer, offer_info_hash);
	};

	auto handler1 = [&](rtc_stream_init init, sha1_hash const& ih) {
		TEST_CHECK(ih == offer_info_hash);
		TEST_CHECK(init.peer_connection);
		TEST_CHECK(init.data_channel);
		init1 = std::move(init);

		std::cout << "Signaling 1: Endpoint is connected" << std::endl;
		endpoint1_connected = true;

		if(endpoint2_connected)
		{
			std::cout << "Test succeeded" << std::endl;
			success = true;
		}
	};

	auto handler2 = [&](rtc_stream_init init, sha1_hash const& ih) {
		TEST_CHECK(ih == offer_info_hash);
		TEST_CHECK(init.peer_connection);
		TEST_CHECK(init.data_channel);
		init2 = std::move(init);

		std::cout << "Signaling 2: Endpoint is connected" << std::endl;
		endpoint2_connected = true;

		if(endpoint1_connected)
		{
			std::cout << "Test succeeded" << std::endl;
			success = true;
		}
	};

	sig1 = std::make_shared<rtc_signaling>(io_context, tor1, handler1);
	sig2 = std::make_shared<rtc_signaling>(io_context, tor2, handler2);

	std::cout << "Signaling 1: Generating 1 offer" << std::endl;
	sig1->generate_offers(1, offer_info_hash, offers_handler);

	run_test();

	ses1.print_alerts(start_time);
	ses2.print_alerts(start_time);

	sig1->close();
	sig2->close();
	drain();
}

void test_stream()
{
	time_point const start_time = clock_type::now();

	session_mock ses1(io_context);
	add_unbound_listen_socket(ses1);
	auto const tor1 = std::make_shared<aux::torrent>(ses1,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	session_mock ses2(io_context);
	add_unbound_listen_socket(ses2);
	auto const tor2 = std::make_shared<aux::torrent>(ses2,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	std::shared_ptr<rtc_signaling> sig1, sig2;
	std::shared_ptr<rtc_stream> stream1, stream2;

	std::vector<char> message(16*1024);
	std::iota(message.begin(), message.end(), char(0));
	std::random_device rd;
	std::shuffle(message.begin(), message.end(), std::mt19937(rd()));

	std::vector<char> message_buffer(message.size());
	boost::asio::mutable_buffer read_buffer(message_buffer.data(), message_buffer.size());

	bool written = false;
	bool received = false;

	auto answer_callback = [&](peer_id const&, rtc_answer const& answer) {
		std::cout << "Signaling 2: Generated an answer" << std::endl;

		std::cout << "Signaling 1: Processing the answer" << std::endl;
		sig1->process_answer(answer);
	};

	auto offers_handler = [&](error_code const& ec, std::vector<rtc_offer> offers) {
		TEST_CHECK(!ec);

		std::cout << "Signaling 1: Generated " << int(offers.size()) << " offer(s)" << std::endl;
		TEST_EQUAL(int(offers.size()), 1);
		if (offers.empty()) return;

		rtc_offer offer = offers[0];
		offer.answer_callback = answer_callback;

		std::cout << "Signaling 2: Processing the offer" << std::endl;
		sig2->process_offer(offer, offer_info_hash);
	};

	auto read_handler = [&](error_code const& ec, std::size_t size) {
		if (success) return;
		TEST_CHECK(!ec);

		std::cout << "Stream 1: Received a message, size=" << message.size() << std::endl;
		TEST_EQUAL(size, message.size());
		TEST_EQUAL(read_buffer.size(), message.size());

		auto begin = static_cast<char const*>(read_buffer.data());
		auto end = begin + read_buffer.size();
		TEST_CHECK(std::equal(begin, end, message.begin(), message.end()));

		std::cout << "Stream 1: Received message checks out" << std::endl;
		received = true;
		if(written)
		{
			std::cout << "Test succeeded" << std::endl;
			success = true;
		}
	};

	auto write_handler = [&](error_code const& ec, std::size_t size) {
		TEST_CHECK(!ec);

		std::cout << "Stream 2: Message has been written, size=" << size << std::endl;
		TEST_EQUAL(size, message.size());

		written = true;
		if(received)
		{
			std::cout << "Test succeeded" << std::endl;
			success = true;
		}
	};

	auto handler1 = [&](rtc_stream_init init, sha1_hash const& ih) {
		TEST_CHECK(ih == offer_info_hash);
		TEST_CHECK(init.peer_connection);
		TEST_CHECK(init.data_channel);

		std::cout << "Signaling 1: Endpoint is connected, creating stream 1" << std::endl;
		stream1 = std::make_shared<rtc_stream>(io_context, init);

		std::cout << "Stream 1: Reading a message" << std::endl;
		stream1->async_read_some(read_buffer, read_handler);
	};

	auto handler2 = [&](rtc_stream_init init, sha1_hash const& ih) {
		TEST_CHECK(ih == offer_info_hash);
		TEST_CHECK(init.peer_connection);
		TEST_CHECK(init.data_channel);

		std::cout << "Signaling 2: Endpoint is connected, creating stream 2" << std::endl;
		stream2 = std::make_shared<rtc_stream>(io_context, init);

		std::cout << "Stream 2: Writing a message, size=" << message.size() << std::endl;
		stream2->async_write_some(boost::asio::const_buffer(message.data(), message.size()), write_handler);
	};

	sig1 = std::make_shared<rtc_signaling>(io_context, tor1, handler1);
	sig2 = std::make_shared<rtc_signaling>(io_context, tor2, handler2);

	std::cout << "Signaling 1: Generating 1 offer" << std::endl;
	sig1->generate_offers(1, offer_info_hash, offers_handler);

	run_test();

	TEST_CHECK(written == true);

	TEST_CHECK(stream1 != nullptr);
	TEST_CHECK(stream2 != nullptr);

	ses1.print_alerts(start_time);
	ses2.print_alerts(start_time);

	if (stream1)
		stream1->close();
	if (stream2)
		stream2->close();

	sig1->close();
	sig2->close();
	drain();
}

// regression test for a bug in rtc_stream_impl::write_data(): when a write's
// total size lands exactly on a max-message-size boundary (i.e. it's an
// exact multiple of the negotiated max message size), the chunk-splitting
// loop left the final chunk's buffer entry in m_write_buffer without
// shrinking or erasing it. Since issue_write()'s driving loop only stops
// once m_write_buffer is empty, this caused an infinite loop: each iteration
// re-sent a spurious 0-byte message and never made progress, spinning the
// network thread and leaking a small allocation every iteration (observed
// as an unbounded, fast climb in RSS -- tens of GB within a minute -- before
// being killed). A remote peer controls the negotiated max message size via
// SDP, so this was remotely triggerable by aligning a write size to it.
void test_write_exact_chunk_boundary()
{
	time_point const start_time = clock_type::now();

	session_mock ses1(io_context);
	add_unbound_listen_socket(ses1);
	auto const tor1 = std::make_shared<aux::torrent>(ses1,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	session_mock ses2(io_context);
	add_unbound_listen_socket(ses2);
	auto const tor2 = std::make_shared<aux::torrent>(ses2,
		false,
		parse_magnet_uri("magnet:?xt=urn:btih:cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"));

	std::shared_ptr<rtc_signaling> sig1, sig2;
	std::shared_ptr<rtc_stream> stream1, stream2;
	std::vector<char> message;

	auto answer_callback = [&](peer_id const&, rtc_answer const& answer) {
		sig1->process_answer(answer);
	};

	auto offers_handler = [&](error_code const& ec, std::vector<rtc_offer> offers) {
		TEST_CHECK(!ec);
		TEST_EQUAL(int(offers.size()), 1);
		if (offers.empty()) return;
		rtc_offer offer = offers[0];
		offer.answer_callback = answer_callback;
		sig2->process_offer(offer, offer_info_hash);
	};

	auto write_handler = [&](error_code const& ec, std::size_t size) {
		std::cout << "Stream 2: write completed, ec: " << ec.message() << " size: " << size
				  << std::endl;
		TEST_CHECK(!ec);
		TEST_EQUAL(size, message.size());
		success = true;
	};

	auto handler1 = [&](rtc_stream_init init, sha1_hash const& ih) {
		TEST_CHECK(ih == offer_info_hash);
		TEST_CHECK(init.peer_connection);
		TEST_CHECK(init.data_channel);
		stream1 = std::make_shared<rtc_stream>(io_context, init);
	};

	auto handler2 = [&](rtc_stream_init init, sha1_hash const& ih) {
		TEST_CHECK(ih == offer_info_hash);
		TEST_CHECK(init.peer_connection);
		TEST_CHECK(init.data_channel);

		// an exact multiple of the negotiated max message size is the
		// boundary condition that used to make write_data() spin forever
		std::size_t const max_message_size = init.data_channel->maxMessageSize();
		TEST_CHECK(max_message_size > 0);
		if (max_message_size == 0)
			return;
		message.assign(3 * max_message_size, char(0x42));

		std::cout << "Signaling 2: Endpoint is connected, writing " << message.size()
				  << " bytes (3x max_message_size=" << max_message_size << ")" << std::endl;
		stream2 = std::make_shared<rtc_stream>(io_context, init);
		stream2->async_write_some(
			boost::asio::const_buffer(message.data(), message.size()), write_handler);
	};

	sig1 = std::make_shared<rtc_signaling>(io_context, tor1, handler1);
	sig2 = std::make_shared<rtc_signaling>(io_context, tor2, handler2);

	std::cout << "Signaling 1: Generating 1 offer" << std::endl;
	sig1->generate_offers(1, offer_info_hash, offers_handler);

	run_test();

	ses1.print_alerts(start_time);
	ses2.print_alerts(start_time);

	if (stream1) stream1->close();
	if (stream2) stream2->close();

	sig1->close();
	sig2->close();
	drain();
}

} // namespace

TORRENT_TEST(parse_endpoint) { test_parse_endpoint(); }
TORRENT_TEST(signaling_offers) { test_offers(); }
TORRENT_TEST(signaling_connectivity) { test_connectivity(); }
TORRENT_TEST(signaling_connectivity_bound) { test_connectivity(make_address("127.0.0.1")); }
TORRENT_TEST(webtorrent_listen_socket) { test_listen_socket_selection(); }
TORRENT_TEST(webtorrent_bind_address) { test_bind_address(); }
TORRENT_TEST(signaling_bound_offer_candidates) { test_bound_offer_candidates(); }
TORRENT_TEST(signaling_no_listen_socket) { test_no_listen_socket(); }
TORRENT_TEST(signaling_stream) { test_stream(); }
TORRENT_TEST(write_exact_chunk_boundary) { test_write_exact_chunk_boundary(); }
#else
TORRENT_TEST(disabled) {}
#endif // TORRENT_USE_RTC
