/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"

#if TORRENT_USE_I2P

#include "i2cp_utils.hpp"
#include "libtorrent/aux_/i2cp_streaming.hpp"

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <utility>

using namespace lt::aux::i2cp;

namespace {

using bytes = std::vector<char>;

std::vector<packet> poll(stream& s, stream::tick const now)
{
	std::vector<packet> ret;
	s.poll(now, ret);
	return ret;
}

// a packet on its way, with its own copy of the payload
struct in_flight
{
	explicit in_flight(packet const& p)
		: m_packet(p)
		, m_payload(p.payload.begin(), p.payload.end())
	{
		m_packet.payload = m_payload;
	}
	in_flight(in_flight const&) = delete;
	in_flight& operator=(in_flight const&) = delete;

	packet const& get() const { return m_packet; }

private:
	packet m_packet;
	bytes m_payload;
};

lt::span<char const> remaining(bytes const& data, std::size_t const pos)
{
	return lt::span<char const>(data).subspan(std::ptrdiff_t(pos));
}

void clear(byte_queue& q) { q.pop_front(q.size()); }

bool has_delay(packet const& p, int const delay)
{
	return (p.flags & packet::delay_included) && p.delay == delay;
}

// a packet from stream 2 to stream 1
packet make_packet(std::uint32_t const sequence, int const flags = 0, int const delay = 0)
{
	packet ret;
	ret.to = 1;
	ret.from = 2;
	ret.sequence = sequence;
	ret.flags = flags;
	ret.delay = delay;
	return ret;
}

// connect stream 1 to stream 2, with a round trip time of 100 ms
void connect(stream& s)
{
	TEST_CHECK(poll(s, 0).at(0).flags & packet::syn);
	s.receive(make_packet(0, packet::syn), 100);
	TEST_CHECK(s.connected());
	// acknowledge the SYN-ACK
	TEST_EQUAL(poll(s, 100).size(), 1);
}

// parse a packet from a that was received by b
std::optional<packet> parse(lt::span<char const> data)
{
	return packet::parse(data, test_identity(1).dest(), test_identity(0).dest());
}
}

// the hashes are of the packets the first version of this code sent
TORRENT_TEST(encode)
{
	auto const a = test_identity(0);
	auto const b = test_identity(1).dest();

	packet p;
	p.from = 0x01020304;
	p.flags = packet::syn | packet::no_ack;
	TEST_EQUAL(
		sha256(p.encode(a, b)), "b6bfab0747687cf7684ea25a30d3dbffb2d27e7b1a1d8351c1d1f27045b11ac7");

	p.to = 0x0a0b0c0d;
	p.flags = packet::syn;
	TEST_EQUAL(
		sha256(p.encode(a, b)), "532d08d11755026edfdf4eb2c48870ef4d22b95dcbf880f32c69bb33498ec1d5");

	bytes payload;
	for (int i = 0; i < 1812; ++i)
		payload.push_back(char(i * 31 + (i >> 8)));
	p.flags = packet::delay_included;
	p.sequence = 77;
	p.ack = 99;
	p.nacks = {80, 81, 90};
	p.delay = 65535;
	p.payload = payload;
	TEST_EQUAL(
		sha256(p.encode(a, b)), "3871a3bf4fa6458fd082247d5194615096e461184f1ffb1464c7d89f066fc41f");

	p.nacks.clear();
	p.flags = 0;
	p.delay = 0;
	p.sequence = 0;
	p.payload = {};
	TEST_EQUAL(
		sha256(p.encode(a, b)), "cbb43d25f7544dc4d165cdcbd4ebde9b1a5c3108b82a03f72b2e24c503268a75");

	bytes const last{'l', 'a', 's', 't'};
	p.flags = packet::close;
	p.sequence = 78;
	p.payload = last;
	TEST_EQUAL(
		sha256(p.encode(a, b)), "85b2a4d0a1205cbd027b97a7780fec391eac5879cecc089a5c52576b3cb94418");

	p.flags = packet::reset;
	p.payload = {};
	TEST_EQUAL(
		sha256(p.encode(a, b)), "9dbce8fc17eb772fff532b5461dc80d081dee921bb9604f9e48da5ce04b2e079");
}

TORRENT_TEST(parse_data)
{
	bytes const payload(4096, 'x');
	packet p;
	p.flags = packet::delay_included;
	p.to = 1;
	p.from = 2;
	p.sequence = 77;
	p.ack = 99;
	p.nacks = {80, 81, 90};
	p.delay = 65535;
	p.payload = payload;
	auto data = p.encode(test_identity(0), test_identity(1).dest());
	auto const q = parse(data);
	TEST_CHECK(q);
	if (!q)
		return;
	TEST_EQUAL(q->to, 1);
	TEST_EQUAL(q->from, 2);
	TEST_EQUAL(q->sequence, 77);
	TEST_EQUAL(q->ack, 99);
	TEST_CHECK(q->nacks == p.nacks);
	TEST_EQUAL(q->delay, 65535);
	TEST_CHECK(q->sender.empty());
	TEST_CHECK(q->payload == p.payload);
	// it's not copied
	TEST_CHECK(q->payload.data() == data.data() + data.size() - 4096);

	// everything ahead of the payload is required
	for (std::ptrdiff_t i = 0; i < std::ptrdiff_t(data.size()) - 4096; ++i)
		TEST_CHECK(!parse(lt::span<char const>(data).first(i)));

	// the payload limit
	data.push_back('x');
	TEST_CHECK(!parse(data));
	data.resize(8193);
	TEST_CHECK(!parse(data));
}

TORRENT_TEST(parse_signed)
{
	auto const a = test_identity(0);
	auto const b = test_identity(1);

	packet p;
	p.flags = packet::syn | packet::no_ack;
	p.from = 123;
	auto data = p.encode(a, b.dest());
	// the first packet comes from someone we don't know yet
	auto const q = packet::parse(data, b.dest(), {});
	TEST_CHECK(q);
	TEST_CHECK(q && q->sender == lt::span<char const>(a.dest()));
	TEST_CHECK(q && q->mtu == 1812);
	TEST_CHECK(packet::parse(data, b.dest(), a.dest()));
	// it's for b
	TEST_CHECK(!packet::parse(data, a.dest(), {}));
	// not from who we expect
	TEST_CHECK(!packet::parse(data, b.dest(), b.dest()));
	for (std::ptrdiff_t i = 0; i < std::ptrdiff_t(data.size()); ++i)
		TEST_CHECK(!packet::parse(lt::span<char const>(data).first(i), b.dest(), {}));
	for (std::size_t i = 0; i < data.size(); ++i)
	{
		data[i] ^= 1;
		TEST_CHECK(!packet::parse(data, b.dest(), {}));
		data[i] ^= 1;
	}

	// a short response may be sent and closed by the first packet
	bytes const payload{'x'};
	p.to = 1;
	p.flags = packet::syn | packet::close;
	p.payload = payload;
	data = p.encode(a, b.dest());
	auto const response = parse(data);
	TEST_CHECK(response && response->payload == p.payload);
	p.flags = packet::syn | packet::reset;
	TEST_CHECK(!parse(p.encode(a, b.dest())));
	p.to = 0;
	p.payload = {};

	for (int const flag : {packet::close, packet::reset})
	{
		p.flags = flag;
		data = p.encode(a, b.dest());
		TEST_CHECK(parse(data));
		// the signature can't be verified without knowing the sender
		TEST_CHECK(!packet::parse(data, b.dest(), {}));
		// the signature is required
		auto unsigned_packet = data;
		unsigned_packet[19] &= ~packet::signed_packet;
		TEST_CHECK(!parse(unsigned_packet));
		data[0] ^= 1;
		TEST_CHECK(!parse(data));
	}
}

TORRENT_TEST(queue)
{
	byte_queue q;
	TEST_CHECK(q.empty());
	std::mt19937 rng(9476);
	std::uint8_t in = 0;
	std::uint8_t out = 0;
	std::size_t size = 0;
	for (int i = 0; i < 3000; ++i)
	{
		bytes chunk(rng() % 4000);
		for (auto& c : chunk)
			c = char(in++);
		q.append(chunk);
		size += chunk.size();
		TEST_EQUAL(q.size(), size);
		std::size_t const consume = rng() % (std::min(size, std::size_t(4200)) + 1);
		auto const front = q.data().first(std::ptrdiff_t(consume));
		TEST_CHECK(std::all_of(
			front.begin(), front.end(), [&](char const c) { return std::uint8_t(c) == out++; }));
		q.pop_front(consume);
		size -= consume;
	}
	TEST_EQUAL(q.size(), size);
	clear(q);
	TEST_CHECK(q.empty());
	TEST_CHECK(q.data().empty());
}

TORRENT_TEST(backpressure)
{
	stream sender(1, 0), receiver(2, 0);
	bytes const data(1024 * 1024, 'x');
	std::size_t pos = 0;
	std::size_t received = 0;
	bool stalled = false;
	for (int now = 0; now < 60000 && received < data.size(); now += 25)
	{
		auto const n = sender.write(remaining(data, pos));
		if (pos < data.size() && !n && receiver.input.size() >= 256 * 1024)
			stalled = true;
		pos += n;
		for (auto const& p : poll(sender, now))
			receiver.receive(p, now);
		for (auto const& p : poll(receiver, now))
			sender.receive(p, now);
		if (now >= 5000)
		{
			received += receiver.input.size();
			clear(receiver.input);
		}
	}
	TEST_CHECK(stalled);
	TEST_EQUAL(received, data.size());
}

// a Java peer stays choked until a packet has a delay below the choke values.
// One of 0 also asks for an immediate ACK.
TORRENT_TEST(unchoke)
{
	stream s(1, 0);
	connect(s);

	s.input.append(bytes(256 * 1024, 'x'));
	TEST_CHECK(has_delay(poll(s, 101).at(0), 65535));
	clear(s.input);
	TEST_CHECK(has_delay(poll(s, 102).at(0), 0));

	// any of them may be lost, and an idle peer has nothing to retransmit
	int repeats = 0;
	for (int now = 103; now < 30000; now += 50)
	{
		for (auto const& p : poll(s, now))
		{
			TEST_CHECK(has_delay(p, 0));
			++repeats;
		}
	}
	TEST_EQUAL(repeats, 7);

	// but not forever
	s.write(bytes(1, 'x'));
	TEST_CHECK(!(poll(s, 30000).at(0).flags & packet::delay_included));
}

// the packets of a transfer must not use up the unchokes
TORRENT_TEST(unchoke_busy)
{
	stream s(1, 0);
	connect(s);
	s.input.append(bytes(256 * 1024, 'x'));
	TEST_CHECK(has_delay(poll(s, 101).at(0), 65535));
	clear(s.input);
	for (std::uint32_t i = 1; i < 50; ++i)
	{
		int const now = 101 + int(i) * 10;
		s.receive(make_packet(i, packet::delay_included), now);
		TEST_CHECK(has_delay(poll(s, now + 6).at(0), 0));
	}
}

TORRENT_TEST(choked)
{
	for (int const delay : {60000, 61000, 65534, 65535})
	{
		stream s(1, 0);
		connect(s);
		s.receive(make_packet(0, packet::delay_included, delay), 101);
		s.write(bytes(10000, 'x'));
		TEST_CHECK(poll(s, 101).empty());

		// one without a delay says nothing about it
		s.receive(make_packet(0), 102);
		TEST_CHECK(poll(s, 102).empty());

		s.receive(make_packet(0, packet::delay_included, 59999), 103);
		TEST_EQUAL(poll(s, 103).size(), 6);
	}
}

// The packet to unchoke us may be lost. Find out with one packet at a time.
TORRENT_TEST(choke_probe)
{
	stream s(1, 0);
	connect(s);
	s.receive(make_packet(0, packet::delay_included, 61000), 101);
	s.write(bytes(10000, 'x'));
	int now = 101;
	std::vector<packet> out;
	for (; now < 10000 && out.empty(); now += 50)
		out = poll(s, now);
	TEST_CHECK(now > 1000 && now < 2000);
	TEST_EQUAL(out.size(), 1);
	TEST_EQUAL(out.at(0).sequence, 1);
	TEST_CHECK(poll(s, now).empty());

	// it's still choked
	auto ack = make_packet(0, packet::delay_included, 61000);
	ack.ack = 1;
	s.receive(ack, now);
	TEST_CHECK(poll(s, now).empty());
	for (out.clear(); now < 10000 && out.empty(); now += 50)
		out = poll(s, now);
	TEST_EQUAL(out.size(), 1);
	TEST_EQUAL(out.at(0).sequence, 2);

	// i2pd accepts packets again without saying so
	ack = make_packet(0);
	ack.ack = 2;
	s.receive(ack, now);
	TEST_CHECK(poll(s, now).size() > 1);
}

// retransmissions to a peer that chokes us are not a sign of it being gone
TORRENT_TEST(long_choke)
{
	stream s(1, 0);
	connect(s);
	s.write(bytes(1, 'x'));
	int probes = 0;
	for (int now = 101; now < 1200000; now += 50)
	{
		for (auto const& p : poll(s, now))
		{
			if (p.sequence == 0)
				continue;
			++probes;
			s.receive(make_packet(0, packet::delay_included, 61000), now);
		}
	}
	TEST_CHECK(probes > 20);
	TEST_CHECK(!s.dead());
}

TORRENT_TEST(ack_delay)
{
	stream s(1, 0);
	connect(s);
	auto acked_after = [&, seq = 0, now = 1000](int const flags, int const delay) mutable {
		s.receive(make_packet(std::uint32_t(++seq), flags, delay), now += 1000);
		int ret = 0;
		while (ret < 1000 && poll(s, now + ret).empty())
			++ret;
		return ret;
	};
	TEST_EQUAL(acked_after(0, 0), 250);
	// a 16th of the round trip
	TEST_EQUAL(acked_after(packet::delay_included, 0), 6);
	TEST_EQUAL(acked_after(packet::delay_included, 100), 100);
	TEST_EQUAL(acked_after(packet::delay_included, 2000), 250);
	TEST_EQUAL(acked_after(packet::delay_included, 61000), 250);

	// there's nothing to acknowledge
	s.receive(make_packet(0, packet::delay_included, 0), 9000);
	TEST_CHECK(poll(s, 9000).empty());
}

// Java I2P asks for prompt ACKs with most of the packets of a large transfer.
// Small packets are expensive in I2P, don't send one for each.
TORRENT_TEST(batched_acks)
{
	for (bool const repeated : {false, true})
	{
		stream s(1, 0);
		TEST_EQUAL(poll(s, 0).size(), 1);
		s.receive(make_packet(0, packet::syn), 1000);
		TEST_EQUAL(poll(s, 1000).size(), 1);

		int acks = 0;
		for (int now = 2000; now < 3000; ++now)
		{
			if (now < 2600 && now % 5 == 0)
			{
				auto const seq = repeated ? 1 : (now - 2000) / 5 + 1;
				s.receive(make_packet(std::uint32_t(seq), packet::delay_included, 0), now);
			}
			acks += int(poll(s, now).size());
		}
		// 120 packets, one ACK every 60 ms
		TEST_CHECK(acks >= 9);
		TEST_CHECK(acks <= 11);
	}
}

// Java I2P retransmits a packet once three ACKs call it missing. Packets that
// tunnels merely reordered must not get that many NACKs before they arrive.
TORRENT_TEST(reordered_nacks)
{
	stream s(1, 0);
	TEST_EQUAL(poll(s, 0).size(), 1);
	s.receive(make_packet(0, packet::syn), 1000);
	TEST_EQUAL(poll(s, 1000).size(), 1);

	// Sent 5 ms apart, with up to 50 ms of jitter. Java asks for prompt ACKs.
	std::multimap<int, std::uint32_t> arrivals;
	for (int i = 1; i <= 120; ++i)
		arrivals.emplace(2000 + i * 5 + i * 37 % 50, std::uint32_t(i));
	std::map<std::uint32_t, int> reports;
	int acks = 0;
	for (int now = 2000; now < 4000; ++now)
	{
		auto const range = arrivals.equal_range(now);
		for (auto i = range.first; i != range.second; ++i)
			s.receive(make_packet(i->second, packet::delay_included, 0), now);
		for (auto const& p : poll(s, now))
		{
			++acks;
			TEST_CHECK(now < 3000 || p.nacks.empty());
			for (auto const n : p.nacks)
				++reports[n];
		}
	}
	for (auto const& r : reports)
		TEST_CHECK(r.second < 3);
	TEST_CHECK(acks >= 4);
	TEST_CHECK(acks < 20);
}

TORRENT_TEST(syn_close)
{
	stream s(1, 0);
	poll(s, 0);
	bytes const payload(100, 'x');
	auto p = make_packet(0, packet::syn | packet::close);
	p.payload = payload;
	s.receive(p, 100);
	TEST_CHECK(s.connected());
	TEST_CHECK(s.eof());
	TEST_CHECK(s.input.data() == p.payload);
}

// The peer sends its SYN again if it didn't get our SYN-ACK
TORRENT_TEST(repeated_syn)
{
	for (int const flags : {packet::syn | 0, packet::syn | packet::no_ack})
	{
		stream s(1, 10000);
		auto syn = make_packet(0, flags);
		syn.to = 0;
		s.receive(syn, 10000);
		TEST_CHECK(poll(s, 10000).at(0).flags & packet::syn);

		s.receive(syn, 15000);
		TEST_CHECK(!s.connected());
		auto const reply = poll(s, 15000);
		TEST_EQUAL(reply.size(), 1);
		TEST_CHECK(reply.at(0).flags & packet::syn);
		TEST_EQUAL(reply.at(0).to, 2);

		s.receive(make_packet(0), 15100);
		TEST_CHECK(s.connected());
	}
}

TORRENT_TEST(stream_ids)
{
	stream s(1, 0);
	connect(s);
	bytes const payload(1, 'x');
	auto p = make_packet(1);
	p.payload = payload;
	for (auto const& ids :
		{std::make_pair(1, 0), std::make_pair(1, 3), std::make_pair(0, 2), std::make_pair(3, 2)})
	{
		p.to = std::uint32_t(ids.first);
		p.from = std::uint32_t(ids.second);
		s.receive(p, 101);
		TEST_CHECK(s.input.empty());
	}
	// a peer that doesn't know the stream has no ID for it
	p = make_packet(0, packet::reset);
	p.from = 0;
	s.receive(p, 102);
	TEST_CHECK(s.dead());
}

// nobody reads what arrives after closing the stream, but the peer needs to
// know we got it
TORRENT_TEST(receive_after_close)
{
	stream s(1, 0);
	connect(s);
	bytes const payload(1000, 'x');
	auto p = make_packet(1);
	p.payload = payload;
	s.receive(p, 101);
	TEST_EQUAL(s.input.size(), 1000);
	s.close();
	TEST_CHECK(s.input.empty());
	for (int const i : {2, 4, 3})
	{
		p.sequence = std::uint32_t(i);
		s.receive(p, 102);
		TEST_CHECK(s.input.empty());
	}
	auto const reply = poll(s, 102);
	TEST_CHECK(reply.at(0).flags & packet::close);
	TEST_EQUAL(reply.at(0).ack, 4);
	TEST_CHECK(reply.at(0).nacks.empty());
}

TORRENT_TEST(idle_gap)
{
	stream sender(1, 0), receiver(2, 0);
	receiver.receive(poll(sender, 0).at(0), 0);
	sender.receive(poll(receiver, 0).at(0), 1);
	receiver.receive(poll(sender, 1).at(0), 1);

	// Lose the first packet and the selective ACK for the second.
	bytes const data(2000, 'x');
	sender.write(data);
	auto const packets = poll(sender, 2);
	TEST_EQUAL(packets.size(), 2);
	receiver.receive(packets.at(1), 2);
	auto const ack = poll(receiver, 252);
	TEST_EQUAL(ack.at(0).ack, 2);
	TEST_EQUAL(ack.at(0).nacks.size(), 1);
	TEST_EQUAL(ack.at(0).nacks.at(0), 1);

	// A silent peer gets only the normal keepalive until it retries.
	int repeats = 0;
	for (int now = 302; now < 60252; now += 50)
		repeats += int(poll(receiver, now).size());
	TEST_EQUAL(repeats, 0);
	TEST_EQUAL(poll(receiver, 60252).size(), 1);

	auto const retry = poll(sender, 60253);
	TEST_EQUAL(retry.at(0).sequence, 1);
	receiver.receive(retry.at(0), 60253);
	TEST_CHECK(receiver.input.data() == lt::span<char const>(data));
	auto const repaired = poll(receiver, 60253);
	TEST_EQUAL(repaired.at(0).ack, 2);
	TEST_CHECK(repaired.at(0).nacks.empty());

	receiver.input.append(bytes(256 * 1024 - data.size(), 'x'));
	TEST_CHECK(has_delay(poll(receiver, 60254).at(0), 65535));
	TEST_CHECK(has_delay(poll(receiver, 65254).at(0), 65535));
	clear(receiver.input);
	TEST_CHECK(has_delay(poll(receiver, 65255).at(0), 0));
}

TORRENT_TEST(loss)
{
	std::mt19937 rng(9475);
	bytes data(240 * 1024, 0);
	for (auto& c : data)
		c = char(rng() & 255);
	stream a(1, 0), b(2, 0);
	std::size_t pos = 0;
	std::multimap<int, in_flight> network;
	for (int now = 0; now < 300000 && !b.eof(); now += 25)
	{
		if (pos < data.size())
			pos += a.write(remaining(data, pos));
		if (pos == data.size())
			a.close();
		for (auto* s : {&a, &b})
		{
			if (s == &b && !b.peer_id())
				continue;
			for (auto const& p : poll(*s, now))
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
			auto const& p = network.begin()->second.get();
			(p.from == 1 ? b : a).receive(p, now);
			network.erase(network.begin());
		}
	}
	TEST_CHECK(b.eof());
	TEST_CHECK(b.input.data() == lt::span<char const>(data));
}

TORRENT_TEST(blackout)
{
	stream a(1, 0), b(2, 0);
	bytes const data(240 * 1024, 'x');
	std::size_t pos = 0;
	std::multimap<int, in_flight> network;
	int probes = 0;
	int now = 0;
	int recovered = 0;
	// the retries are up to 45 seconds apart
	for (; now < 62000 + 45000 && !b.eof(); now += 25)
	{
		if (now == 2000)
		{
			TEST_CHECK(!b.input.empty());
			TEST_CHECK(b.input.size() < data.size());
			network.clear();
		}
		pos += a.write(remaining(data, pos));
		if (pos == data.size())
			a.close();
		for (auto* s : {&a, &b})
		{
			if (s == &b && !b.peer_id())
				continue;
			for (auto const& p : poll(*s, now))
			{
				if (now >= 2000 && now < 62000)
					++probes;
				else
					network.emplace(now + 250, p);
				// the first probe that gets through
				if (s == &a && now >= 62000 && p.sequence && !recovered)
					recovered = now;
			}
		}
		while (!network.empty() && network.begin()->first <= now)
		{
			auto const& p = network.begin()->second.get();
			(p.from == 1 ? b : a).receive(p, now);
			network.erase(network.begin());
		}
	}
	// and then it takes at most four round trips
	TEST_CHECK(now - recovered <= 2000);
	TEST_CHECK(probes > 0 && probes < 32);
	TEST_CHECK(!a.dead() && !b.dead());
	TEST_CHECK(b.eof());
	TEST_CHECK(b.input.data() == lt::span<char const>(data));
}

TORRENT_TEST(backoff)
{
	// Without a reply the SYN starts at seven seconds and backs off even
	// though the congestion window has already been reduced. The round trip may
	// be what takes so long, so it goes up to 90 seconds.
	stream a(1, 0);
	for (int const due : {0, 7000, 21000, 49000, 105000, 195000})
	{
		if (due > 0)
			TEST_CHECK(poll(a, due - 1).empty());
		auto const packets = poll(a, due);
		TEST_EQUAL(packets.size(), std::size_t(1));
		if (!packets.empty())
			TEST_CHECK(packets.front().flags & packet::syn);
	}
}

TORRENT_TEST(refill)
{
	stream a(1, 0), b(2, 0);
	for (auto const& p : poll(a, 0))
		b.receive(p, 250);
	for (auto const& p : poll(b, 250))
		a.receive(p, 500);
	a.write(bytes(16000, 'x'));
	TEST_EQUAL(poll(a, 500).size(), std::size_t(7));
	// The entire flight was lost. A reply to the probes should immediately
	// release the other four packets instead of starting another probe cycle.
	auto probes = poll(a, 2250);
	TEST_EQUAL(probes.size(), std::size_t(3));
	for (auto const& p : probes)
		b.receive(p, 2500);
	for (auto const& p : poll(b, 2750))
		a.receive(p, 3000);
	TEST_CHECK(poll(a, 3000).size() >= 4);
}

namespace {
struct transfer_result
{
	int duration = 0;
	// the number of retransmissions
	int repeated = 0;
};

// Send ``size`` bytes over a network with a constant latency, until the sender
// knows that they arrived. It loses the first transmission of the packets in
// ``lost``, and the first ACK for the end of the stream if ``lose_last_ack`` is
// set.
transfer_result transfer(int const latency,
	std::size_t const size,
	std::set<std::uint32_t> lost,
	bool lose_last_ack = false)
{
	stream a(1, 0), b(2, 0);
	bytes const data(size, 'x');
	std::size_t pos = 0;
	std::multimap<int, in_flight> network;
	std::set<std::uint32_t> sent;
	transfer_result ret;
	int now = 0;
	auto const send = [&](stream& s) {
		if (&s == &b && !b.peer_id())
			return;
		if (&s == &a && a.connected() && pos < data.size())
		{
			pos += a.write(remaining(data, pos));
			if (pos == data.size())
				a.close();
		}
		for (auto const& p : poll(s, now))
		{
			if (&s == &a && p.sequence)
			{
				ret.repeated += !sent.insert(p.sequence).second;
				if (lost.erase(p.sequence))
					continue;
			}
			if (&s == &b && b.eof() && std::exchange(lose_last_ack, false))
				continue;
			network.emplace(now + latency, p);
		}
	};
	for (; now < 1000000 && !a.flushed(); now += 50)
	{
		while (!network.empty() && network.begin()->first <= now)
		{
			auto const& p = network.begin()->second.get();
			auto& s = p.from == 1 ? b : a;
			s.receive(p, now);
			network.erase(network.begin());
			send(s);
		}
		send(a);
		send(b);
	}
	ret.duration = now;
	TEST_CHECK(a.flushed());
	TEST_CHECK(lost.empty() && !lose_last_ack);
	TEST_CHECK(b.eof());
	TEST_CHECK(b.input.data() == lt::span<char const>(data));
	return ret;
}
}

// With a round trip longer than the initial timeout, every packet is sent again
// before it's acknowledged. That must not keep us from learning the round trip
// time.
TORRENT_TEST(long_round_trip)
{
	for (int const latency : {3600, 5000, 15000, 30000})
	{
		auto const r = transfer(latency, 100 * 1024, {});
		TEST_CHECK(r.duration < 20 * latency);
		// only the first flight
		TEST_CHECK(r.repeated <= 7);
	}
}

// One missing packet that times out does not mean the network went silent, if
// the ones after it are acknowledged. They must not be sent again.
TORRENT_TEST(timeout_with_acks)
{
	for (int const latency : {500, 1500})
	{
		auto const r = transfer(latency, 200000, {34, 50});
		TEST_EQUAL(r.repeated, 2);
	}
}

// the packets with no others before or after them to reveal the loss
TORRENT_TEST(lose_first_or_last)
{
	// 111 packets
	for (std::uint32_t const lost : {1u, 111u})
	{
		auto const r = transfer(100, 200000, {lost});
		TEST_EQUAL(r.repeated, 1);
		TEST_CHECK(r.duration < 4000);
	}
	auto const r = transfer(100, 200000, {}, true);
	TEST_CHECK(r.repeated >= 1 && r.repeated <= 3);
	TEST_CHECK(r.duration < 4000);
}

// One ACK for a whole window is one measurement of the round trip time, not one
// for every packet. Otherwise the variance drops to nothing, and packets that
// are a little late are taken for lost.
TORRENT_TEST(late_packet)
{
	stream s(1, 0);
	connect(s);
	int now = 1000;
	auto ack = make_packet(0);
	// the round trip time alternates between 1000 and 1100 ms
	for (int i = 0; i < 20; ++i)
	{
		s.write(bytes(100000, 'x'));
		ack.ack = poll(s, now).back().sequence;
		now += i % 2 ? 1000 : 1100;
		s.receive(ack, now);
	}

	s.write(bytes(100000, 'x'));
	auto const flight = poll(s, now);
	TEST_CHECK(flight.size() > 50);
	auto const first = flight.front().sequence;
	ack.ack = flight.back().sequence;
	ack.nacks = {first};
	now += 1000;
	s.receive(ack, now);
	auto const resent = [&] {
		auto const packets = poll(s, now);
		return std::any_of(
			packets.begin(), packets.end(), [&](packet const& p) { return p.sequence == first; });
	};
	TEST_CHECK(!resent());
	now += 100;
	TEST_CHECK(!resent());
	// but don't wait forever
	now += 600;
	TEST_CHECK(resent());
}

// One packet never arrives, while the ones after it are acknowledged. Every
// packet from the peer says again what's missing. That must not use up the
// retries in a second, and neither may silence after some of them.
TORRENT_TEST(repeated_nack)
{
	for (std::size_t const silent_after : {3u, 9u, 100u})
	{
		stream s(1, 0);
		connect(s);
		s.write(bytes(5 * 1812, 'x'));
		auto ack = make_packet(0);
		ack.nacks.push_back(1);
		std::vector<int> sent;
		std::map<int, std::uint32_t> arrivals;
		int now = 100;
		for (; now < 200000 && !s.dead(); now += 50)
		{
			while (!arrivals.empty() && arrivals.begin()->first <= now)
			{
				ack.ack = arrivals.begin()->second;
				arrivals.erase(arrivals.begin());
			}
			if (ack.ack > 0 && sent.size() < silent_after)
				s.receive(ack, now);
			if (now % 800 == 0)
				s.write(bytes(1, 'x'));
			for (auto const& p : poll(s, now))
			{
				if (p.sequence == 1)
					sent.push_back(now);
				else if (p.sequence)
					arrivals[now + 100] = std::max(ack.ack, p.sequence);
			}
		}
		TEST_CHECK(s.dead());
		sent.push_back(now);
		// two quick ones, then the timeout doubles, up to 45 seconds
		std::vector<int> const delays{350, 350, 1000, 2000, 4000, 8000, 16000, 32000, 45000};
		TEST_EQUAL(sent.size(), delays.size() + 1);
		if (sent.size() != delays.size() + 1)
			continue;
		for (std::size_t i = 0; i < delays.size(); ++i)
		{
			int const delay = sent[i + 1] - sent[i];
			TEST_CHECK(delay >= delays[i] - 100 && delay <= delays[i] + 50);
		}
	}
}

// An ACK for an old retransmission must not bring back the timeout of an
// outage, once we know the round trip time again.
TORRENT_TEST(late_ack_after_outage)
{
	stream s(1, 0);
	connect(s);
	s.write(bytes(2 * 1812, 'x'));
	int now = 100;
	for (; now < 63200; now += 50)
		poll(s, now);
	auto ack = make_packet(0);
	ack.ack = 2;
	ack.nacks = {1};
	s.receive(ack, now);
	s.write(bytes(1, 'x'));
	TEST_EQUAL(poll(s, now).back().sequence, 3);
	now += 100;
	ack.ack = 3;
	s.receive(ack, now);
	poll(s, now);
	now += 100;
	ack.nacks.clear();
	s.receive(ack, now);

	s.write(bytes(1, 'x'));
	TEST_EQUAL(poll(s, now).size(), 1);
	int const sent = now;
	do
		now += 50;
	while (now < sent + 60000 && poll(s, now).empty());
	TEST_EQUAL(now - sent, 1000);
}

// When the network responds again, only packets that had timed out are lost
TORRENT_TEST(refill_overdue)
{
	stream s(1, 0);
	connect(s);
	s.write(bytes(1812, 'x'));
	TEST_EQUAL(poll(s, 100).size(), 1);
	s.write(bytes(4 * 1812, 'x'));
	TEST_EQUAL(poll(s, 1050).size(), 4);
	auto const probe = poll(s, 1100);
	TEST_EQUAL(probe.size(), 1);
	TEST_EQUAL(probe.at(0).sequence, 1);
	auto ack = make_packet(0);
	ack.ack = 1;
	s.receive(ack, 1200);
	for (int now = 1200; now < 2050; now += 50)
		TEST_CHECK(poll(s, now).empty());
}

// Each packet has its own timeout. Packets that are overdue when the peer falls
// silent don't have to wait for another one, even if there are too many to probe.
TORRENT_TEST(refill_mixed_timeouts)
{
	stream s(1, 0);
	connect(s);
	s.write(bytes(2 * 1812, 'x'));
	auto ack = make_packet(0);
	ack.nacks = {1};
	std::set<std::uint32_t> resent;
	for (int now = 100; now < 4500; now += 50)
	{
		if (now == 1600)
			s.write(bytes(1, 'x'));
		if (now == 2200)
			s.write(bytes(4 * 1812, 'x'));
		if (now == 200)
			ack.ack = 2;
		if (now == 1700)
			ack.ack = 3;
		// the reply to the probes
		if (now == 3900)
		{
			ack.ack = 5;
			ack.nacks.clear();
			s.receive(ack, now);
		}
		if (now >= 200 && now < 2200)
			s.receive(ack, now);
		for (auto const& p : poll(s, now))
			if (now > 2200)
				resent.insert(p.sequence);
	}
	TEST_CHECK(resent == (std::set<std::uint32_t>{1, 4, 5, 6, 7}));
}

// A reply to one of the probes doesn't make the others wait longer
TORRENT_TEST(partial_probe_ack)
{
	stream s(1, 0);
	connect(s);
	s.write(bytes(2 * 1812, 'x'));
	TEST_EQUAL(poll(s, 100).size(), 2);
	for (int const due : {1100, 3100, 7100, 15100})
	{
		TEST_CHECK(poll(s, due - 1).empty());
		TEST_EQUAL(poll(s, due).size(), 2);
	}
	auto ack = make_packet(0);
	ack.ack = 1;
	s.receive(ack, 15200);
	TEST_CHECK(poll(s, 31199).empty());
	auto const out = poll(s, 31200);
	TEST_EQUAL(out.size(), 1);
	TEST_EQUAL(out.at(0).sequence, 2);
}

// The retransmit timer has a limit, however much the round trip time varies
TORRENT_TEST(nack_delay_limit)
{
	stream s(1, 0);
	TEST_EQUAL(poll(s, 0).size(), 1);
	s.receive(make_packet(0, packet::syn), 20000);
	s.write(bytes(2 * 1812, 'x'));
	TEST_EQUAL(poll(s, 20000).size(), 2);
	auto ack = make_packet(0);
	ack.ack = 2;
	ack.nacks = {1};
	s.receive(ack, 60000);
	TEST_CHECK(poll(s, 64999).empty());
	TEST_EQUAL(poll(s, 65000).size(), 1);
}

// A peer that keeps asking us to stop is alive, but that's no reason to send
// it the same packet all the time
TORRENT_TEST(choked_nack)
{
	stream s(1, 0);
	connect(s);
	s.write(bytes(10000, 'x'));
	auto ack = make_packet(0, packet::delay_included, 61000);
	ack.ack = poll(s, 100).back().sequence;
	ack.nacks = {1};
	int sent = 0;
	int now = 200;
	for (; now < 600000; now += 50)
	{
		s.receive(ack, now);
		for (auto const& p : poll(s, now))
			sent += p.sequence == 1;
	}
	TEST_CHECK(!s.dead());
	// 63 seconds of increasing delays, then one every 45 seconds
	TEST_CHECK(sent >= 15 && sent <= 20);

	// it has room again
	ack.delay = 0;
	std::vector<packet> out;
	for (int const end = now + 500; now < end && out.empty(); now += 50)
	{
		s.receive(ack, now);
		out = poll(s, now);
	}
	TEST_CHECK(!out.empty() && out.front().sequence == 1);
}

// The packet telling us to resume may acknowledge everything after the missing
// packet as well, or come after one that does
TORRENT_TEST(unchoke_with_ack)
{
	for (bool const separate : {false, true})
	{
		stream s(1, 0);
		connect(s);
		s.write(bytes(2 * 1812, 'x'));
		auto ack = make_packet(0, packet::delay_included, 61000);
		int now = 100;
		for (; now < 63200; now += 50)
		{
			poll(s, now);
			s.receive(ack, now);
		}
		ack.ack = 2;
		ack.nacks = {1};
		if (separate)
		{
			ack.flags = 0;
			s.receive(ack, now);
			TEST_CHECK(poll(s, now).empty());
			now += 50;
			ack.flags = packet::delay_included;
		}
		ack.delay = 0;
		s.receive(ack, now);
		auto out = poll(s, now);
		for (int const end = now + 1000; now < end && out.empty(); now += 50)
			out = poll(s, now);
		TEST_CHECK(!out.empty() && out.front().sequence == 1);
	}
}

// Don't hold on to the memory when only the CLOSE is left to be acknowledged
TORRENT_TEST(close_releases_buffer)
{
	for (bool const close_first : {false, true})
	{
		stream s(1, 0);
		connect(s);
		s.write(bytes(1000, 'x'));
		TEST_EQUAL(poll(s, 100).size(), 1);
		TEST_CHECK(s.send_buffer_size() >= 1000);
		auto ack = make_packet(0);
		ack.ack = 1;
		if (!close_first)
			s.receive(ack, 200);
		s.close();
		TEST_EQUAL(poll(s, 200).size(), 1);
		if (close_first)
			s.receive(ack, 200);
		poll(s, 250);
		TEST_CHECK(!s.flushed());
		TEST_EQUAL(s.send_buffer_size(), 0);
	}
}
#else
TORRENT_TEST(dummy) {}
#endif
