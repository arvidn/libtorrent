/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp_streaming.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/assert.hpp"
#include "libtorrent/hasher.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <utility>

namespace libtorrent::aux::i2cp {
namespace {
// A long tunnel stall should cost a few probes, not an entire window.
// Bound the wait so the stream can resume when a new tunnel is built.
constexpr int probes = 3;

// the IDs, sequence number, ACK, NACK count, resend delay, flags and options size
constexpr int fixed_header_size = 22;
constexpr int max_packet_size = 8192;
constexpr int max_payload_size = 4096;
constexpr int default_mtu = 1812;

// consumed bytes are moved out of a byte_queue in chunks of at least this size
constexpr std::size_t compact_threshold = 64 * 1024;

void append_bytes(std::vector<char>& out, span<char const> bytes)
{
	out.insert(out.end(), bytes.begin(), bytes.end());
}
}

std::vector<char> packet::encode(identity const& local, destination const& peer) const
{
	bool const sign = (flags & (syn | close | reset)) != 0;
	// the first packet of a stream has the hash of its receiver instead of NACKs
	bool const include_hash = (flags & syn) && to == 0;
	std::size_t nacks_size = nacks.size() * 4;
	if (flags & syn)
		nacks_size = include_hash ? std::size_t(sha256_hash::size()) : 0;
	int bits = flags;
	std::size_t options_size = 0;
	if (flags & delay_included)
		options_size += 2;
	if (flags & syn)
	{
		bits |= from_included | max_size;
		options_size += local.dest().size() + 2;
	}
	if (sign)
	{
		bits |= signed_packet;
		options_size += signature{}.size();
	}

	std::vector<char> ret;
	ret.reserve(fixed_header_size + nacks_size + options_size + std::size_t(payload.size()));
	auto ptr = std::back_inserter(ret);
	write_uint32(to, ptr);
	write_uint32(from, ptr);
	write_uint32(sequence, ptr);
	write_uint32(ack, ptr);
	write_uint8(nacks_size / 4, ptr);
	if (include_hash)
		append_bytes(ret, hasher256(peer).final());
	else if (!(flags & syn))
		for (auto const n : nacks)
			write_uint32(n, ptr);
	// resend delay
	write_uint8(0, ptr);
	write_uint16(bits, ptr);
	write_uint16(options_size, ptr);
	if (flags & delay_included)
		write_uint16(delay, ptr);
	if (flags & syn)
	{
		append_bytes(ret, local.dest());
		write_uint16(default_mtu, ptr);
	}
	auto const signature_pos = std::ptrdiff_t(ret.size());
	if (sign)
		ret.resize(ret.size() + signature{}.size());
	append_bytes(ret, payload);
	if (sign)
	{
		// the signature covers the packet with zeros in its place
		signature const sig = local.sign(ret);
		std::copy(sig.begin(), sig.end(), ret.begin() + signature_pos);
	}
	return ret;
}

std::optional<packet> packet::parse(
	span<char const> const data, destination const& local, span<char const> peer)
{
	if (data.size() < fixed_header_size || data.size() > max_packet_size)
		return {};
	packet p;
	char const* ptr = data.data();
	p.to = read_uint32(ptr);
	p.from = read_uint32(ptr);
	p.sequence = read_uint32(ptr);
	p.ack = read_uint32(ptr);
	int const num_nacks = read_uint8(ptr);
	if (data.size() < fixed_header_size + num_nacks * 4)
		return {};
	span<char const> const nacks(ptr, num_nacks * 4);
	// skip the resend delay
	ptr += nacks.size() + 1;
	p.flags = read_uint16(ptr);
	int const options_size = read_uint16(ptr);
	p.payload = data.subspan(fixed_header_size + nacks.size());
	// offline signatures and unknown options are not supported
	if (options_size > p.payload.size() || p.payload.size() - options_size > max_payload_size
		|| (p.flags & 0xa00))
		return {};
	auto opts = p.payload.first(options_size);
	p.payload = p.payload.subspan(options_size);

	auto const read_option = [&opts](int const size) {
		auto const ret = opts.first(size);
		opts = opts.subspan(size);
		return ret;
	};
	if (p.flags & delay_included)
	{
		if (opts.size() < 2)
			return {};
		char const* opt = read_option(2).data();
		p.delay = read_uint16(opt);
	}
	if (p.flags & from_included)
	{
		int const size = int(local.size());
		if (opts.size() < size || !valid_destination(opts.first(size)))
			return {};
		p.sender = read_option(size);
		if (!peer.empty() && p.sender != peer)
			return {};
		peer = p.sender;
	}
	if (p.flags & syn)
	{
		if ((p.flags & reset) || p.sender.empty() || !p.from || p.sequence != 0)
			return {};
		// the hash prevents the packet from being replayed to someone else
		if (p.to == 0 ? nacks != span<char const>(hasher256(local).final()) : !nacks.empty())
			return {};
	}
	else
	{
		p.nacks.reserve(std::size_t(num_nacks));
		for (char const* n = nacks.begin(); n != nacks.end();)
			p.nacks.push_back(read_uint32(n));
	}
	if (p.flags & max_size)
	{
		if (opts.size() < 2)
			return {};
		char const* opt = read_option(2).data();
		p.mtu = read_uint16(opt);
	}
	if (!(p.flags & signed_packet))
	{
		if ((p.flags & (syn | close | reset)) || !opts.empty())
			return {};
		return p;
	}

	signature sig;
	if (opts.size() != std::ptrdiff_t(sig.size()) || !valid_destination(peer))
		return {};
	std::copy(opts.begin(), opts.end(), sig.begin());
	std::array<char, max_packet_size> signed_data;
	std::copy(data.begin(), data.end(), signed_data.begin());
	std::fill_n(signed_data.begin() + (opts.data() - data.data()), sig.size(), char(0));
	if (!verify(sig, span<char const>(signed_data).first(data.size()), peer))
		return {};
	return p;
}

span<char const> byte_queue::data() const
{
	return span<char const>(m_buffer).subspan(std::ptrdiff_t(m_consumed));
}

void byte_queue::append(span<char const> const bytes) { append_bytes(m_buffer, bytes); }

void byte_queue::pop_front(std::size_t const bytes)
{
	TORRENT_ASSERT(bytes <= size());
	m_consumed += bytes;
	// Move at most as many bytes as were consumed, to make this constant time
	// per byte.
	if (m_consumed == m_buffer.size() || (m_consumed >= compact_threshold && m_consumed >= size()))
	{
		m_buffer.erase(m_buffer.begin(), m_buffer.begin() + std::ptrdiff_t(m_consumed));
		m_consumed = 0;
	}
}

byte_queue& byte_queue::operator=(byte_queue&& rhs) noexcept
{
	std::vector<char> old;
	old.swap(m_buffer);
	m_buffer.swap(rhs.m_buffer);
	m_consumed = std::exchange(rhs.m_consumed, std::size_t(0));
	return *this;
}

stream::stream(std::uint32_t id, tick now)
	: m_id(id)
	, m_received(now)
	, m_sent(now)
{}

std::size_t stream::write(span<char const> const data)
{
	if (m_closing || m_dead || data.empty())
		return 0;
	// Bound queued writes independently of the congestion window. A full window
	// takes 227 KiB, there's always room for more.
	auto const size = std::min(
		{data.size(), 128 * 1024 - unsent().size(), 256 * 1024 - std::ptrdiff_t(m_output.size())});
	m_output.append(data.first(size));
	return std::size_t(size);
}

void stream::close()
{
	m_closing = true;
	input = {};
	for (auto& entry : m_early)
		entry.second.data = {};
}

stream::tick stream::base_timeout() const
{
	return m_rtt ? std::clamp<tick>(m_rtt + 4 * m_variance + 250, 1000, max_timeout())
				 : initial_timeout;
}

// Try again at least every 45 seconds during an outage. Two slow tunnels can
// make a round trip take a minute though, and that may be the reason for the
// silence as long as there is no measurement.
stream::tick stream::max_timeout() const
{
	return m_rtt ? std::max<tick>(45000, m_rtt * 3 / 2) : 90000;
}

// After two retries, back off. The rest should not run out in a second just
// because the peer keeps telling us that the packet is missing. m_timeout may
// be backed off already.
stream::tick stream::backoff(sent const& item) const
{
	return std::min(max_timeout(), base_timeout() << std::max(0, item.tries - 3));
}

void stream::acknowledge(packet const& p, tick now)
{
	// a peer that doesn't know our ID hasn't received anything
	if ((p.flags & packet::no_ack) || p.to == 0 || p.ack >= m_next || !m_peer)
		return;
	// Take only one per ACK. A sample for every packet of a large window would
	// make the average follow the last ACK, and leave no variance.
	tick sample = 0;
	for (auto i = m_flight.begin(); i != m_flight.end() && i->first <= p.ack;)
	{
		auto& item = i->second;
		if (std::find(p.nacks.begin(), p.nacks.end(), i->first) != p.nacks.end())
		{
			item.missing = true;
			++i;
			continue;
		}
		m_probe = false;
		// Retransmissions make the RTT sample ambiguous.
		if (item.tries == 1)
		{
			sample = std::max<tick>(1, now - item.time);
			m_sampled = std::max(m_sampled, item.time);
		}
		// Keep the longer timeout until there is a sample. If the round trip
		// takes longer than m_timeout, there would never be one.
		else if (item.time > m_sampled)
			m_timeout = std::max(m_timeout, item.timeout);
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
		// i2pd doesn't tell us when to resume, but it doesn't acknowledge packets
		// it had no room for either
		if (i->first + 1 >= m_choke_end)
			m_choked = 0;
		m_progress = now;
		i = m_flight.erase(i);
	}
	if (sample)
	{
		m_variance = m_rtt ? (3 * m_variance + std::abs(m_rtt - sample)) / 4 : sample / 2;
		m_rtt = m_rtt ? (7 * m_rtt + sample) / 8 : sample;
		m_timeout = base_timeout();
	}
	auto const start = m_flight.empty() ? m_output_sent : m_flight.begin()->second.offset;
	m_output.pop_front(std::size_t(start - m_output_start));
	m_output_start = start;
}

span<char const> stream::unsent() const
{
	return m_output.data().subspan(std::ptrdiff_t(m_output_sent - m_output_start));
}

void stream::deliver(span<char const> const data, bool const close)
{
	if (!m_eof && !m_closing)
		input.append(data);
	if (close)
		m_eof = true;
	++m_expected;
}

void stream::receive(packet const& p, tick now)
{
	// only the first packet from the peer is sent without knowing our ID
	if (p.to ? p.to != m_id : !(p.flags & packet::syn))
		return;
	if (p.flags & packet::reset)
	{
		m_dead = true;
		return;
	}
	if (m_peer && p.from != m_peer)
		return;
	if (p.flags & packet::syn)
	{
		m_peer = p.from;
		if (p.mtu)
			m_mtu = std::clamp(p.mtu, 512, default_mtu);
	}
	if (!m_peer)
		return;
	m_received = now;
	bool const choked = m_choked != 0;
	acknowledge(p, now);
	bool const choke = (p.flags & packet::delay_included) && p.delay >= min_choke_delay;
	if (p.flags & packet::delay_included)
	{
		m_choked = choke ? now + m_timeout : 0;
		m_choke_end = m_next;
	}
	if (choke || (choked && !m_choked))
	{
		// The network didn't lose these packets, the peer had no room for
		// them. Don't give up on it, and try again once it has. Until then,
		// keep backing off.
		for (auto& entry : m_flight)
		{
			auto& item = entry.second;
			item.tries = std::min(item.tries, choke ? 6 : 2);
			if (!choke)
				item.timeout = 0;
		}
	}
	if (!p.sequence && !(p.flags & packet::syn))
		return;

	bool const duplicate = p.sequence < m_expected || m_early.count(p.sequence);
	bool const missing = p.sequence > m_expected
		|| (!m_early.empty() && m_early.rbegin()->first > m_expected + m_early.size());
	// Piggyback ACKs when possible, but avoid delaying a small write
	// for more than a quarter second.
	if (!m_pending)
		m_ack = now + 250;
	++m_pending;
	if (duplicate || (p.flags & (packet::syn | packet::close)))
		m_ack = now;
	// Java I2P retransmits a packet after three NACKs. Give the ones that
	// were merely reordered a moment to arrive.
	else if (missing)
		m_ack = std::min(m_ack, now + std::min<tick>(m_rtt / 32, 30));
	else if (m_pending >= 4 || !m_early.empty())
		m_ack = now;
	else if (p.flags & packet::delay_included)
		m_ack = std::min(m_ack, now + p.delay);
	// The peer didn't get our SYN-ACK. An ACK alone doesn't tell it our ID.
	auto const first = m_flight.find(0);
	if (duplicate && (p.flags & packet::syn) && first != m_flight.end())
		first->second.time = now - timeout(first->second);
	// Keep a slot for every hole we NACK, even when the application stalls.
	if (duplicate || p.sequence - m_expected >= 256 || input.size() >= 512 * 1024)
		return;
	bool const close = (p.flags & packet::close) != 0;
	if (p.sequence != m_expected)
	{
		auto const data = m_closing ? span<char const>{} : p.payload;
		m_early.emplace(p.sequence, early{{data.begin(), data.end()}, close});
		return;
	}
	deliver(p.payload, close);
	while (!m_early.empty() && m_early.begin()->first == m_expected)
	{
		auto const& next = m_early.begin()->second;
		deliver(next.data, next.close);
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
	if (item.size)
		p.payload =
			m_output.data().subspan(std::ptrdiff_t(item.offset - m_output_start), item.size);
	if (m_delay >= 0)
	{
		p.flags |= packet::delay_included;
		p.delay = m_delay;
	}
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

void stream::poll(tick const now, std::vector<packet>& out)
{
	out.clear();
	// Give idle peers five one-minute keepalives before giving up.
	if (now - m_received >= 300000)
		m_dead = true;
	if (m_dead)
		return;
	// All that's left is to have the CLOSE acknowledged.
	if (m_closing && m_output.empty())
		m_output = {};
	// Advertise backpressure halfway to the hard limit to leave room for
	// packets already in flight.
	bool const full = input.size() >= 256 * 1024;
	if (m_full && !full)
		m_unchoke_end = now + 8 * m_timeout;
	bool const unchoke = !full && now < m_unchoke_end;
	m_delay = full ? 65535 : unchoke ? 0 : -1;
	// A peer with nothing left to retransmit can't tell that it missed an
	// unchoke, repeat it.
	bool const signal = full != m_full || (full && now - m_sent >= 5000)
		|| (unchoke && m_early.empty() && now - m_sent >= m_timeout);
	m_full = full;
	// Packets still waiting for a refill slot are no longer on the wire.
	// Count only the ones that can actually elicit a reply.
	auto const active = [](auto const& entry) { return !entry.second.lost; };
	auto const oldest = std::find_if(m_flight.begin(), m_flight.end(), active);
	// A missing packet is not silence, if the ones after it are acknowledged.
	bool const probe = oldest != m_flight.end()
		&& now - std::max(oldest->second.time, m_progress) >= timeout(oldest->second);
	if (probe)
		m_probe = true;

	int room = int(m_window) - int(std::count_if(m_flight.begin(), m_flight.end(), active));
	// One NACK is enough once the packet has had time to arrive.
	// Reordered ACKs must not use up the retransmit budget in a burst.
	auto const patience =
		m_rtt ? std::clamp<tick>(m_rtt + 6 * m_variance, 100, max_timeout()) : m_timeout;
	auto const retry_delay = [&](sent const& item) {
		return item.tries < 3 ? patience : std::max(patience, backoff(item));
	};
	for (auto& entry : m_flight)
	{
		auto& item = entry.second;
		if (m_probe)
		{
			if (!probe)
				break;
			if (item.lost || now - item.time < timeout(item))
				continue;
			if (out.size() >= probes)
			{
				item.lost = true;
				continue;
			}
		}
		else if (item.lost)
		{
			if (room <= 0)
				continue;
			--room;
		}
		else if (!item.missing || now - item.time < retry_delay(item))
			continue;
		auto const expired = timeout(item);
		// Eight retries leave several chances for a new tunnel to take over.
		if (++item.tries > 9)
		{
			m_dead = true;
			out.clear();
			return;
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
			item.timeout = std::min(max_timeout(), 2 * expired);
		item.time = now;
		item.missing = false;
		item.lost = false;
		out.push_back(make_packet(entry.first, item));
		// Pace the refill across polls so one stream cannot monopolize the router.
		if (out.size() >= 8)
			break;
	}
	while (m_next == 0
		|| (!m_probe && connected() && m_flight.size() < std::size_t(m_window)
			&& (!m_choked || (now >= m_choked && m_flight.empty()))))
	{
		if (!m_flight.empty() && m_next - m_flight.begin()->first >= max_window)
			break;
		int flags = 0;
		std::ptrdiff_t size = 0;
		if (m_next == 0)
			flags = packet::syn;
		else
		{
			auto const next = unsent();
			if (next.empty() && (!m_closing || m_sent_close))
				break;
			size = std::min(next.size(), m_mtu);
			if (size == next.size() && m_closing)
			{
				flags = packet::close;
				m_sent_close = true;
			}
		}
		auto const i = m_flight.emplace(m_next, sent{flags, m_output_sent, size, now}).first;
		m_output_sent += size;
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
}
}
#endif
