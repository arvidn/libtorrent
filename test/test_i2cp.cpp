/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "test.hpp"
#include "libtorrent/aux_/i2cp.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/i2cp_stream.hpp"
#include "libtorrent/i2p_stream.hpp"
#include <random>

using namespace lt::aux::i2cp;

TORRENT_TEST(i2cp_cancel)
{
	lt::settings_pack settings;
	TEST_EQUAL(settings.get_int(lt::settings_pack::i2p_protocol), int(lt::settings_pack::i2p_sam));
	lt::io_context ios;
	auto session = std::make_shared<lt::aux::i2cp_session>(ios);
	int calls = 0;
	{
		lt::aux::i2cp_stream socket(session, session->endpoint());
		socket.async_connect({}, [&](lt::error_code ec) {
			TEST_CHECK(ec == boost::asio::error::not_connected);
			++calls;
		});
		auto moved = std::move(socket);
		moved.cancel();
		moved.close();
		TEST_EQUAL(calls, 0);
	}
	ios.run();
	TEST_EQUAL(calls, 1);
}

TORRENT_TEST(i2cp_wire)
{
	identity const a, b;
	TEST_CHECK(lt::is_valid_i2p_destination(encode_destination(a.destination)));
	auto const config = a.session_config({{"inbound.length", "2"}}, 1234);
	TEST_CHECK(config.substr(0, 391) == a.destination);
	TEST_EQUAL(read(config.substr(391, 2)), config.size() - 391 - 2 - 8 - 64);
	TEST_EQUAL(read(config.substr(config.size() - 72, 8)), 1234u);
	TEST_CHECK(config.substr(config.size() - 64) == a.sign(config.substr(0, config.size() - 64)));
	auto const request = integer(1, 2) + integer(1, 1) + std::string(36, 'a') + integer(100000, 8);
	auto const ls = a.lease_set(request, 10);
	TEST_EQUAL(ls.size(), std::size_t(581));
	TEST_CHECK(ls.substr(480, 64) == a.sign(ls.substr(0, 480)));
	TEST_CHECK(a.lease_set(request + request, 10).empty());
	TEST_CHECK(a.lease_set(request, 101).empty());
	TEST_CHECK(a.lease_set(request.substr(1), 10).empty());
	std::vector<char> out;
	auto message = gzip("sample", 123, 456, 6);
	TEST_EQUAL(read(message.substr(4, 2)), 123u);
	TEST_EQUAL(read(message.substr(6, 2)), 456u);
	TEST_EQUAL(int(message[9]), 6);
	for (std::size_t i = 0; i < message.size(); ++i)
		TEST_CHECK(!inflate(message.substr(0, i), out));
	TEST_CHECK(inflate(message, out));
	TEST_EQUAL(std::string(out.begin(), out.end()), "sample");
	message.back() ^= 1;
	TEST_CHECK(!inflate(message, out));
	TEST_CHECK(!inflate(gzip(std::string(8193, 'a'), 0, 0, 6), out));

	packet p, q;
	p.flags = packet::syn | packet::no_ack;
	p.from = 123;
	auto data = p.encode(a, b.destination);
	TEST_CHECK(packet::decode(data, q, b.destination, {}));
	TEST_CHECK(!packet::decode(data, q, a.destination, {}));
	for (std::size_t i = 0; i < data.size(); ++i)
		TEST_CHECK(!packet::decode(data.substr(0, i), q, b.destination, {}));
	data.back() ^= 1;
	TEST_CHECK(!packet::decode(data, q, b.destination, {}));
	for (int const flag : {packet::close, packet::reset})
	{
		p.flags = flag;
		data = p.encode(a, b.destination);
		TEST_CHECK(packet::decode(data, q, b.destination, a.destination));
		data[0] ^= 1;
		TEST_CHECK(!packet::decode(data, q, b.destination, a.destination));
	}
	p.flags = 0;
	p.payload.resize(4097);
	TEST_CHECK(!packet::decode(p.encode(a, b.destination), q, b.destination, a.destination));
}

TORRENT_TEST(i2cp_backpressure)
{
	stream sender(1, 0), receiver(2, 0);
	std::string const data(1024 * 1024, 'x');
	std::size_t pos = 0;
	std::size_t received = 0;
	bool stalled = false;
	for (int now = 0; now < 60000 && received < data.size(); now += 25)
	{
		auto const n = sender.write(lt::string_view(data).substr(pos));
		if (pos < data.size() && !n && receiver.input.size() >= 256 * 1024)
			stalled = true;
		pos += n;
		for (auto& p : sender.poll(now))
			receiver.receive(std::move(p), now);
		for (auto& p : receiver.poll(now))
			sender.receive(std::move(p), now);
		if (now >= 5000)
		{
			received += receiver.input.size();
			receiver.input.clear();
		}
	}
	TEST_CHECK(stalled);
	TEST_EQUAL(received, data.size());
}

TORRENT_TEST(i2cp_idle_gap)
{
	stream sender(1, 0), receiver(2, 0);
	receiver.receive(sender.poll(0).at(0), 0);
	sender.receive(receiver.poll(0).at(0), 1);
	receiver.receive(sender.poll(1).at(0), 1);

	// Lose the first packet and the selective ACK for the second.
	std::string const data(2000, 'x');
	sender.write(data);
	auto const packets = sender.poll(2);
	TEST_EQUAL(packets.size(), 2);
	receiver.receive(packets.at(1), 2);
	auto const ack = receiver.poll(252);
	TEST_EQUAL(ack.at(0).ack, 2);
	TEST_EQUAL(ack.at(0).nacks.size(), 1);
	TEST_EQUAL(ack.at(0).nacks.at(0), 1);

	// A silent peer gets only the normal keepalive until it retries.
	int repeats = 0;
	for (int now = 302; now < 60252; now += 50)
		repeats += int(receiver.poll(now).size());
	TEST_EQUAL(repeats, 0);
	TEST_EQUAL(receiver.poll(60252).size(), 1);

	auto const retry = sender.poll(60253);
	TEST_EQUAL(retry.at(0).sequence, 1);
	receiver.receive(retry.at(0), 60253);
	TEST_CHECK(receiver.input == data);
	auto const repaired = receiver.poll(60253);
	TEST_EQUAL(repaired.at(0).ack, 2);
	TEST_CHECK(repaired.at(0).nacks.empty());

	receiver.input.resize(256 * 1024);
	TEST_EQUAL(receiver.poll(60254).at(0).delay, 65535);
	TEST_EQUAL(receiver.poll(65254).at(0).delay, 65535);
	receiver.input.clear();
	TEST_EQUAL(receiver.poll(65255).at(0).delay, 0);
}

TORRENT_TEST(i2cp_loss)
{
	std::mt19937 rng(9475);
	std::string data(240 * 1024, 0);
	for (auto& c : data)
		c = char(rng() & 255);
	stream a(1, 0), b(2, 0);
	std::size_t pos = 0;
	std::multimap<int, packet> network;
	for (int now = 0; now < 300000 && !b.eof(); now += 25)
	{
		if (pos < data.size())
			pos += a.write(lt::string_view(data).substr(pos));
		if (pos == data.size())
			a.close();
		for (auto* s : {&a, &b})
		{
			if (s == &b && !b.peer_id())
				continue;
			for (auto const& p : s->poll(now))
			{
				if (rng() % 10 == 0)
					continue;
				network.emplace(now + int(rng() % 250), p);
				if (rng() % 5 == 0)
					network.emplace(now + 500, p);
			}
		}
		while (!network.empty() && network.begin()->first <= now)
		{
			auto const& p = network.begin()->second;
			(p.from == 1 ? b : a).receive(p, now);
			network.erase(network.begin());
		}
	}
	TEST_CHECK(b.eof());
	TEST_CHECK(b.input == data);
}
TORRENT_TEST(i2cp_blackout)
{
	stream a(1, 0), b(2, 0);
	std::string const data(240 * 1024, 'x');
	std::size_t pos = 0;
	std::multimap<int, packet> network;
	int probes = 0;
	for (int now = 0; now < 75000 && !b.eof(); now += 25)
	{
		if (now == 2000)
		{
			TEST_CHECK(!b.input.empty());
			TEST_CHECK(b.input.size() < data.size());
			network.clear();
		}
		pos += a.write(lt::string_view(data).substr(pos));
		if (pos == data.size())
			a.close();
		for (auto* s : {&a, &b})
		{
			if (s == &b && !b.peer_id())
				continue;
			for (auto& p : s->poll(now))
			{
				if (now >= 2000 && now < 62000)
					++probes;
				else
					network.emplace(now + 250, std::move(p));
			}
		}
		while (!network.empty() && network.begin()->first <= now)
		{
			auto const& p = network.begin()->second;
			(p.from == 1 ? b : a).receive(p, now);
			network.erase(network.begin());
		}
	}
	TEST_CHECK(probes > 0 && probes < 32);
	TEST_CHECK(!a.dead() && !b.dead());
	TEST_CHECK(b.eof());
	TEST_CHECK(b.input == data);
}

TORRENT_TEST(i2cp_backoff)
{
	// Without a reply the SYN starts at seven seconds and backs off even
	// though the congestion window has already been reduced.
	stream a(1, 0);
	for (int const due : {0, 7000, 21000, 49000, 94000, 139000})
	{
		if (due > 0)
			TEST_CHECK(a.poll(due - 1).empty());
		auto const packets = a.poll(due);
		TEST_EQUAL(packets.size(), std::size_t(1));
		if (!packets.empty())
			TEST_CHECK(packets.front().flags & packet::syn);
	}
}

TORRENT_TEST(i2cp_refill)
{
	stream a(1, 0), b(2, 0);
	for (auto& p : a.poll(0))
		b.receive(std::move(p), 250);
	for (auto& p : b.poll(250))
		a.receive(std::move(p), 500);
	a.write(std::string(16000, 'x'));
	TEST_EQUAL(a.poll(500).size(), std::size_t(7));
	// The entire flight was lost. A reply to the probes should immediately
	// release the other four packets instead of starting another probe cycle.
	auto probes = a.poll(2250);
	TEST_EQUAL(probes.size(), std::size_t(3));
	for (auto& p : probes)
		b.receive(std::move(p), 2500);
	for (auto& p : b.poll(2750))
		a.receive(std::move(p), 3000);
	TEST_CHECK(a.poll(3000).size() >= 4);
}
#endif
