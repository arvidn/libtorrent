/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp_stream.hpp"
#include <algorithm>
#include <cmath>

namespace libtorrent::aux::i2cp {
namespace {
// A long tunnel stall should cost a few probes, not an entire window.
// Bound the wait so the stream can resume when a new tunnel is built.
constexpr stream::tick max_timeout = 45000;
constexpr int probes = 3;
}

stream::stream(std::uint32_t id, tick now)
	: m_id(id)
	, m_received(now)
	, m_sent(now)
{}

std::size_t stream::write(string_view data)
{
	if (m_closing || m_dead || data.empty())
		return 0;
	// Bound queued writes independently of the congestion window.
	auto const size = std::min(data.size(), 128 * 1024 - m_output.size());
	m_output.append(data.data(), size);
	return size;
}

void stream::acknowledge(packet const& p, tick now)
{
	if ((p.flags & packet::no_ack) || p.ack >= m_next || !m_peer)
		return;
	for (auto i = m_flight.begin(); i != m_flight.end() && i->first <= p.ack;)
	{
		auto& item = i->second;
		if (std::find(p.nacks.begin(), p.nacks.end(), i->first) != p.nacks.end())
		{
			item.missing = true;
			++i;
			continue;
		}
		if (m_probe)
		{
			m_refill = m_probe;
			m_probe = 0;
		}
		// Retransmissions make the RTT sample ambiguous.
		if (item.tries == 1)
		{
			auto const sample = std::max<tick>(1, now - item.time);
			m_variance = m_rtt ? (3 * m_variance + std::abs(m_rtt - sample)) / 4 : sample / 2;
			m_rtt = m_rtt ? (7 * m_rtt + sample) / 8 : sample;
			m_timeout = std::clamp<tick>(m_rtt + 4 * m_variance + 250, 1000, max_timeout);
		}
		// CUBIC grows back to the previous peak in elapsed time. A linear
		// increase per RTT can take minutes over long tunnels.
		double step = 1;
		if (m_window >= m_threshold)
		{
			double const seconds_since_loss = double(now - m_shrunk) / 1000.;
			double const t = seconds_since_loss - std::cbrt((m_peak - m_threshold) / 0.4);
			double const target = std::min(m_window * 1.5, m_peak + 0.4 * t * t * t);
			step = std::max(1., target - m_window) / m_window;
		}
		m_window = std::min(double(max_window), m_window + step);
		i = m_flight.erase(i);
	}
}

void stream::receive(packet p, tick now)
{
	if ((p.to && p.to != m_id) || (m_peer && p.from && p.from != m_peer))
		return;
	if (p.flags & packet::reset)
	{
		m_dead = true;
		return;
	}
	if (p.flags & packet::syn)
	{
		m_peer = p.from;
		if (p.mtu)
			m_mtu = std::size_t(std::clamp(p.mtu, 512, 1812));
	}
	if (!m_peer)
		return;
	m_received = now;
	m_choked = p.delay > 60000 ? now + 15000 : 0;
	acknowledge(p, now);
	if (!p.sequence && !(p.flags & packet::syn))
		return;

	bool const duplicate = p.sequence < m_expected || m_early.count(p.sequence);
	// Piggyback ACKs when possible, but avoid delaying a small write
	// for more than a quarter second.
	if (!m_pending)
		m_ack = now + 250;
	if (++m_pending >= 4 || duplicate || (p.flags & (packet::syn | packet::close))
		|| (p.sequence == m_expected && !m_early.empty()))
		m_ack = now;
	// Keep a slot for every hole we NACK, even when the application stalls.
	if (duplicate || p.sequence - m_expected >= 256 || input.size() >= 512 * 1024)
		return;
	m_early.emplace(p.sequence, std::move(p));
	while (!m_early.empty() && m_early.begin()->first == m_expected)
	{
		auto const& next = m_early.begin()->second;
		if (!m_eof)
			input += next.payload;
		if (next.flags & packet::close)
			m_eof = true;
		++m_expected;
		m_early.erase(m_early.begin());
	}
}

packet stream::make_packet(std::uint32_t seq, sent const& item) const
{
	packet p;
	p.to = m_peer;
	p.from = m_id;
	p.sequence = seq;
	p.flags = item.flags;
	p.payload = item.data;
	if (m_full)
		p.delay = 65535;
	if (!m_peer)
		p.flags |= packet::no_ack;
	else
	{
		p.ack = m_early.empty() ? m_expected - 1 : m_early.rbegin()->first;
		for (auto i = m_expected; i < p.ack; ++i)
			if (!m_early.count(i))
				p.nacks.push_back(i);
	}
	return p;
}

std::vector<packet> stream::poll(tick now)
{
	std::vector<packet> out;
	// Give idle peers five one-minute keepalives before giving up.
	if (now - m_received >= 300000)
		m_dead = true;
	if (m_dead)
		return out;
	// Advertise backpressure halfway to the hard limit to leave room for
	// packets already in flight.
	bool const full = input.size() >= 256 * 1024;
	bool const signal = full != m_full || (full && now - m_sent >= 5000);
	m_full = full;
	// Packets still waiting for a refill slot are no longer on the wire.
	// Count only the ones that can actually elicit a reply.
	auto const active = [this](auto const& entry) { return entry.second.time >= m_refill; };
	auto const oldest = std::find_if(m_flight.begin(), m_flight.end(), active);
	auto const timeout = [this](sent const& i) { return i.timeout ? i.timeout : m_timeout; };
	bool const probe =
		oldest != m_flight.end() && now - oldest->second.time >= timeout(oldest->second);
	if (probe)
		m_probe = now;

	int room = 0;
	if (m_refill && !m_probe)
	{
		int const count = int(std::count_if(m_flight.begin(), m_flight.end(), active));
		if (count == int(m_flight.size()))
			m_refill = 0;
		room = int(m_window) - count;
	}
	// One NACK is enough once the packet has had time to arrive.
	// Reordered ACKs must not use up the retransmit budget in a burst.
	auto const patience = m_rtt ? std::max<tick>(100, m_rtt + 6 * m_variance) : m_timeout;
	for (auto& entry : m_flight)
	{
		auto& item = entry.second;
		if (m_probe)
		{
			if (!probe || out.size() >= probes)
				break;
			if (!active(entry) || now - item.time < timeout(item))
				continue;
		}
		else if (!active(entry))
		{
			if (room <= 0)
				continue;
			--room;
		}
		else if (!item.missing || now - item.time < patience)
			continue;
		// Eight retries leave several chances for a new tunnel to take over.
		if (++item.tries > 9)
		{
			m_dead = true;
			return {};
		}
		// Reduce once per flight, even if an entire window was lost.
		if (entry.first >= m_recovery)
		{
			m_recovery = m_next;
			m_peak = m_window;
			m_shrunk = now;
			m_threshold = std::max(2., m_window * (probe ? 0.5 : 0.7));
			m_window = m_threshold;
		}
		if (probe)
			item.timeout = std::min(max_timeout, 2 * timeout(item));
		item.time = now;
		item.missing = false;
		out.push_back(make_packet(entry.first, item));
		// Pace the refill across polls so one stream cannot monopolize the router.
		if (out.size() >= 8)
			break;
	}
	while (m_next == 0
		|| (!m_probe && connected() && now >= m_choked && m_flight.size() < std::size_t(m_window)))
	{
		if (!m_flight.empty() && m_next - m_flight.begin()->first >= max_window)
			break;
		int flags = 0;
		std::string payload;
		if (m_next == 0)
			flags = packet::syn;
		else
		{
			if (m_output.empty() && (!m_closing || m_sent_close))
				break;
			payload = m_output.substr(0, m_mtu);
			m_output.erase(0, payload.size());
			if (m_output.empty() && m_closing)
			{
				flags = packet::close;
				m_sent_close = true;
			}
		}
		auto const i = m_flight.emplace(m_next, sent{flags, std::move(payload), now}).first;
		out.push_back(make_packet(m_next, i->second));
		++m_next;
	}
	// Repeating a NACK during silence restarts i2pd's retransmission timer.
	if (out.empty() && m_peer && (signal || (m_pending && now >= m_ack) || now - m_sent >= 60000))
		out.push_back(make_packet(0, sent{}));
	if (!out.empty())
	{
		m_pending = 0;
		m_sent = now;
	}
	return out;
}
}
#endif
